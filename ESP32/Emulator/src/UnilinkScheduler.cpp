// =============================================================================
// UnilinkScheduler.cpp — planowanie nadawania (kolejka TX, granty, Slave Break)
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "Config.h"
#include "Diagnostics.h"

namespace UnilinkProtocol {
namespace detail {

namespace {

void loadNextSlot(unsigned long now)
{
    const bool cdTextAllowed = (CdChanger::mechState() == MechState::Playing) &&
                               !CdChanger::isSeeking() && !s_displayYielded &&
                               s_shown.valid && (s_shown.status == 0x00) && (s_shown.seconds != 0xFF);

    // 1. Pilne ramki protokolowe (status 0x9C, DiscID 0xC5/0xD5, magazynek 0x95/0x97)
    //    maja pierwszenstwo przed wszystkim.
    if (!s_txQueue.isEmpty()) {
        const int prio = s_txQueue.peekPriority();
        if (prio < Tx::PRIO_CD_TEXT) {
            Tx::TxItem item;
            if (s_txQueue.dequeue(item)) {
                if (item.len == 16 && item.bytes[2] == 0xC0) {
                    const DisplayKey qk = keyFromC0(item.bytes);
                    const DisplayKey nk = keyNow();
                    if (qk.disc != nk.disc || qk.track != nk.track || qk.status != nk.status) {
                        loadNextSlot(now);
                        return;
                    }
                }
                s_slotClaimBase = UnilinkBus::claimsSent();
                UnilinkBus::loadGrant(item.bytes, item.len, s_claimMask);
                s_slotKind          = SlotKind::Queued;
                s_slotCarriesScreen = (item.len == 16 && item.bytes[2] == 0xC0);
                s_slotIsStatusC0    = s_slotCarriesScreen;
                if (s_slotCarriesScreen) s_slotKey = keyFromC0(item.bytes);
                return;
            }
        }
    }

    // 2. Ramka ekranu (0xC0 lub 1 Hz tick 0x90) ma pierwszenstwo przed CD-TEXTem,
    //    dzieki czemu licznik 1 Hz nigdy nie potyka sie w trakcie wysylania nazw.
    if (needDisplayFrame(now)) {
        loadDisplaySlot(now);
        return;
    }

    // 3. W oknie miedzy sekundami wysylamy oczekujace segmenty CD-TEXT (D2/DA/D7).
    if (!s_txQueue.isEmpty() && cdTextAllowed) {
        Tx::TxItem item;
        if (s_txQueue.dequeue(item)) {
            s_slotClaimBase     = UnilinkBus::claimsSent();
            UnilinkBus::loadGrant(item.bytes, item.len, s_claimMask);
            s_slotKind          = SlotKind::Queued;
            s_slotCarriesScreen = false;
            s_slotIsStatusC0    = false;
            return;
        }
    }

    if (s_slotKind != SlotKind::None) {
        UnilinkBus::clearGrant();
        s_slotKind          = SlotKind::None;
        s_slotCarriesScreen = false;
        s_slotIsStatusC0    = false;
    }
}

bool displaySlotStale()
{
    const DisplayKey k = keyNow();
    if (k.disc != s_slotKey.disc || k.track != s_slotKey.track || k.status != s_slotKey.status) return true;
    if (k.status == 0x00 && s_slotKey.seconds == 0xFF && k.seconds != 0xFF) return true;
    if (s_slotKey.seconds == 0xFF) return false;
    return k.minutes != s_slotKey.minutes || k.seconds != s_slotKey.seconds || k.flags != s_slotKey.flags;
}

void maybeBreak(unsigned long now)
{
    // Slot zawiera tylko ramki dozwolone w biezacym stanie (ekran wylacznie po
    // wyborze zrodla), wiec Break nie zalezy od wyboru — rejestracja 30 31 70 ..
    // po appoint idzie wlasnym Breakiem, jak w oryginale.
    if (!s_busActive || !s_appointed) {
        s_breakAwaitingPoll = false;
        return;
    }
    // Ochrona przed kolizja z odpowiedzia wewnetrznych urzadzen radia (np. 0x3B lub 0x71).
    if ((long)(now - s_suppressBreakUntilMs) < 0) return;

    if (s_breakAwaitingPoll) {
        if (now - s_breakDoneMs < BREAK_POLL_WAIT_MS) return;
        // Radio nie odpowiedzialo w oknie BREAK_POLL_WAIT_MS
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

void clearPendingTx()
{
    s_txQueue.clear();
    UnilinkBus::clearGrant();
    s_slotKind          = SlotKind::None;
    s_slotCarriesScreen = false;
    s_slotIsStatusC0    = false;
    s_breakAwaitingPoll = false;
}

void loadDisplaySlot(unsigned long now)
{
    (void)now;
    uint8_t f[16];
    DisplayKey key;
    const int n = buildDisplayFrame(f, key);
    s_slotClaimBase = UnilinkBus::claimsSent();
    UnilinkBus::loadGrant(f, n, s_claimMask);
    s_slotKind          = SlotKind::Display;
    s_slotKey           = key;
    s_slotCarriesScreen = true;
    s_slotIsStatusC0    = (f[2] == 0xC0 || f[2] == 0x8E);
}

void onTrackNavigated(unsigned long now)
{
    clearPendingTx();
    resetCdTextCache();
    loadDisplaySlot(now);
}

void trackGrants(unsigned long now)
{
    const uint32_t claims = UnilinkBus::claimsSent();
    if (claims != s_claimsSeen) {
        s_claimsSeen  = claims;
        s_lastClaimMs = now;
    }
    const uint32_t served = UnilinkBus::grantsServed();
    if (served != s_grantsSeen) {
        s_grantsSeen = served;
        if (s_slotKind != SlotKind::None && s_slotCarriesScreen) {
            s_shown = s_slotKey;
            if (s_shown.seconds != 0xFF) s_lastTimeFrameMs = now;
            s_justEndedSeek = false;
        }
        s_slotKind          = SlotKind::None;
        s_slotCarriesScreen = false;
        s_slotIsStatusC0    = false;
    }
}

void scheduleTx(unsigned long now)
{
    if (!s_appointed || !s_busActive) {
        if (s_slotKind != SlotKind::None) {
            UnilinkBus::clearGrant();
            s_slotKind          = SlotKind::None;
            s_slotCarriesScreen = false;
            s_slotIsStatusC0    = false;
        }
        s_breakAwaitingPoll = false;
        return;
    }

    // Nie ruszamy slotu ani nie wywolujemy Slave Break, dopoki przerwanie
    // aktualnie taktuje odpowiedz na magistrali.
    if (UnilinkBus::isTransmitting()) return;

    const MechState ms = CdChanger::mechState();
    if (ms == MechState::Init || !s_selected || s_displayYielded) {
        if (s_slotKind == SlotKind::Display) {
            UnilinkBus::clearGrant();
            s_slotKind          = SlotKind::None;
            s_slotCarriesScreen = false;
            s_slotIsStatusC0    = false;
        }
        if (s_txQueue.isEmpty() || s_displayYielded) {
            s_breakAwaitingPoll = false;
            return;
        }
    }

    // Jezeli przerwanie odrzucilo nadawanie grantu (abort) i przywrocilo bufor,
    // ale s_slotKind byl juz wyczyszczony lub odwrotnie, synchronizujemy stan.
    if (s_slotKind != SlotKind::None && !UnilinkBus::grantLoaded()) {
        s_slotKind          = SlotKind::None;
        s_slotCarriesScreen = false;
        s_slotIsStatusC0    = false;
    }

    const bool claimInFlight = (s_slotKind != SlotKind::None) &&
                               UnilinkBus::claimsSent() != s_slotClaimBase &&
                               (now - s_lastClaimMs) < CLAIM_GRANT_WAIT_MS;
    if (!claimInFlight) {
        if (s_slotKind == SlotKind::None) {
            loadNextSlot(now);
        } else if (s_slotKind == SlotKind::Display) {
            if (ms == MechState::Init || !s_selected || s_displayYielded) {
                UnilinkBus::clearGrant();
                s_slotKind          = SlotKind::None;
                s_slotCarriesScreen = false;
                s_slotIsStatusC0    = false;
            } else if (!s_txQueue.isEmpty() && s_txQueue.peekPriority() < Tx::PRIO_CD_TEXT) {
                // Pilne zadanie protokolowe (np. 84 95 / 84 97 / 9C / D5) zastepuje slot ekranu
                // TYLKO jesli slot NIE niesie ramki statusu 0xC0/0x8E (ekran musi zobaczyc zmiane natychmiast)
                if (!s_slotIsStatusC0) {
                    loadNextSlot(now);
                }
            } else if (displaySlotStale()) {
                loadDisplaySlot(now);
            }
        }
    }
    if (s_slotKind != SlotKind::None && !claimInFlight) maybeBreak(now);
}

} // namespace detail
} // namespace UnilinkProtocol
