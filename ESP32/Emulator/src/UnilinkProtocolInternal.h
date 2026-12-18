#ifndef UNILINK_PROTOCOL_INTERNAL_H
#define UNILINK_PROTOCOL_INTERNAL_H

// =============================================================================
// UnilinkProtocolInternal.h — wspólne struktury i helpery wewnątrz modułu
// UnilinkProtocol (wsparcie wielu wirtualnych zmieniarek NUM_CHANGERS).
// =============================================================================
// Podział modułu:
//   * UnilinkProtocol.cpp    — sesja z radiem, dekodowanie ramek/komend, busTask, NVS
//   * UnilinkFramesTx.cpp    — budowanie ramek statusu/ekranu/magazynka/DiscID
//   * UnilinkDisplayText.cpp — obsługa CD-Text (0xD2/0xDA/0xD7, 0xC9/0xD9) i OBD
//   * UnilinkScheduler.cpp   — kolejka TX, sloty grantów, arbitraż Slave Break
// =============================================================================

#include "UnilinkProtocol.h"
#include "CdChanger.h"
#include "Config.h"
#include "Diagnostics.h"
#include "TxQueue.h"
#include "UnilinkBus.h"

namespace UnilinkProtocol {
namespace detail {

using MechState  = CdChanger::MechState;
using RepeatMode = CdChanger::RepeatMode;
using Frame      = UnilinkBus::Frame;

// Domyslne maski w arbitrazu 01 15: 31 10 02 14 -> 0x04, 32 10 02 18 -> 0x08.
inline uint8_t defaultClaimMask(uint8_t unit)
{
    return (unit == 0) ? 0x04 : 0x08;
}

struct DisplayKey {
    uint8_t disc;
    uint8_t track;
    uint8_t status;
    uint8_t minutes;   // 0xFF = czas nieznany ("--:--")
    uint8_t seconds;
    uint8_t flags;     // dolny nibbel flag przy numerze plyty (0x8 / 0xB / 0xA)
    bool    valid;
};

enum class SlotKind : uint8_t { None, Queued, Display };

struct ProtoStats {
    uint16_t pings, poll15, claims, grants, breaks, breakNoPoll, breakNoWave, bad;
};

// Stan pojedynczej wirtualnej zmieniarki CD (0 = ZM1 / CD2, 1 = ZM2 / CD3, ...).
struct VirtualUnit {
    // --- Sesja i adres ---
    volatile bool    appointed;
    bool             appointConfirmed;
    volatile uint8_t myAddr;
    uint8_t          nvsAddr;
    uint8_t          claimMask;
    uint8_t          rawAppointCmd2;
    bool             selected;
    bool             displayYielded;
    unsigned long    appointMs;
    unsigned long    anyoneAnsweredMs;
    uint8_t          anyoneAttempts;
    bool             discoveryRejected;
    volatile unsigned long lastOwnPingMs;

    // --- Kolejka TX i slot grantu ---
    Tx::TxQueue   txQueue;
    DisplayKey    shown;
    SlotKind      slotKind;
    DisplayKey    slotKey;
    bool          slotCarriesScreen;
    bool          slotIsStatusC0;
    uint32_t      slotClaimBase;
    uint32_t      grantsSeen;
    uint32_t      claimsSeen;
    unsigned long lastClaimMs;
    unsigned long lastTimeFrameMs;
    bool          justEndedSeek;

    // --- CD-TEXT ---
    uint8_t                  textFlagState;   // 0 = 0x8, 1 = 0xB, 2 = 0xA
    uint8_t                  textPassSent;    // 0 = nic, 1 = pass 1, 2 = pass 2
    uint8_t                  textSentDisc;
    uint8_t                  textSentTrack;
    RepeatMode               textSentRepeat;
    Diagnostics::SystemError textSentError;
    bool                     wasSeeking;
    unsigned long            lastObdMs;

    // --- Cache NVS ---
    uint8_t       savedAddr;
    uint8_t       savedMask;
    bool          savedAlloc;
};

// --- Współdzielony stan sesji i nadawania (zdefiniowany w UnilinkProtocol.cpp) ---
extern VirtualUnit      s_units[NUM_CHANGERS];
extern volatile bool    s_busActive;

extern unsigned long    s_lastPoll15Ms;
extern unsigned long    s_nextBreakMs;
extern bool             s_breakAwaitingPoll;
extern unsigned long    s_breakDoneMs;
extern uint8_t          s_breakFailStreak;
extern uint8_t          s_noWaveStreak;
extern unsigned long    s_suppressBreakUntilMs;

extern ProtoStats       s_stat;

// --- UnilinkFramesTx.cpp ---
void       buildDeviceInfo(uint8_t addr, uint8_t* f);
uint8_t    discFlagsNibble(uint8_t unit);
DisplayKey keyNow(uint8_t unit);
DisplayKey keyFromC0(const uint8_t* b);
bool       screenChanged(uint8_t unit, const DisplayKey& k);
int        buildDisplayFrame(uint8_t unit, uint8_t* f, DisplayKey& key);
bool       needDisplayFrame(uint8_t unit, unsigned long now);

void enqueueFrame(uint8_t unit, uint8_t priority, const uint8_t* bytes, int len);
void enqueueShort(uint8_t unit, uint8_t rad, uint8_t cmd1, uint8_t cmd2, uint8_t prio);
void enqueueMiddle(uint8_t unit, uint8_t rad, uint8_t cmd1, uint8_t cmd2, const uint8_t* d, uint8_t prio);
void enqueueChangerRegistration(uint8_t unit);
void enqueueDiscId(uint8_t unit, uint8_t disc, bool discChangeVariant);
void onDiscChanged(uint8_t unit, uint8_t disc);
void enqueueMagazineMap(uint8_t unit);
void enqueueDiscInfo(uint8_t unit, uint8_t disc);

// --- UnilinkDisplayText.cpp ---
bool    textQueued(uint8_t unit);
void    enqueueTextEnd(uint8_t unit);
bool    enqueueTrackTextBlock(uint8_t unit, bool withEndMarker, bool force);
void    enqueueDiscTextBlock(uint8_t unit, uint8_t disc);
void    enqueueTextField8(uint8_t unit, bool isDisc, int field);
uint8_t discFromRequest(uint8_t unit, const Frame& fr);
void    resetCdTextCache(uint8_t unit);
void    serviceCdText(uint8_t unit, unsigned long now);

// --- UnilinkScheduler.cpp ---
void clearPendingTx(uint8_t unit);
void clearAllPendingTx();
void loadDisplaySlot(uint8_t unit, unsigned long now);
void onTrackNavigated(uint8_t unit, unsigned long now);
void trackGrants(unsigned long now);
void scheduleTx(unsigned long now);

} // namespace detail
} // namespace UnilinkProtocol

#endif // UNILINK_PROTOCOL_INTERNAL_H
