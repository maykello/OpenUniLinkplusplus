#ifndef UNILINK_PROTOCOL_INTERNAL_H
#define UNILINK_PROTOCOL_INTERNAL_H

// =============================================================================
// UnilinkProtocolInternal.h — wspólne struktury i helpery wewnątrz modułu
// UnilinkProtocol (nie jest częścią publicznego API).
// =============================================================================
// Podział modułu:
//   * UnilinkProtocol.cpp    — sesja z radiem, dekodowanie ramek/komend, busTask, NVS
//   * UnilinkFramesTx.cpp    — budowanie ramek statusu/ekranu/magazynka/DiscID
//   * UnilinkDisplayText.cpp — obsługa CD-Text (0xD2/0xDA/0xD7, 0xC9/0xD9) i OBD
//   * UnilinkScheduler.cpp   — kolejka TX, slot grantu, arbitraż Slave Break
// =============================================================================

#include "UnilinkProtocol.h"
#include "CdChanger.h"
#include "TxQueue.h"
#include "UnilinkBus.h"

namespace UnilinkProtocol {
namespace detail {

using MechState  = CdChanger::MechState;
using RepeatMode = CdChanger::RepeatMode;
using Frame      = UnilinkBus::Frame;

// Maska w arbitrazu 01 15 = dolny nibbel CMD2 ramki appoint (31 10 02 14 -> 0x04).
constexpr uint8_t CLAIM_MASK_DEFAULT = 0x04;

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

// --- Współdzielony stan sesji i nadawania (zdefiniowany w UnilinkProtocol.cpp) ---
extern volatile bool    s_appointed;
extern volatile uint8_t s_myAddr;
extern uint8_t          s_claimMask;
extern bool             s_selected;
extern bool             s_displayYielded;
extern volatile bool    s_busActive;

extern Tx::TxQueue      s_txQueue;
extern DisplayKey       s_shown;
extern SlotKind         s_slotKind;
extern DisplayKey       s_slotKey;
extern bool             s_slotCarriesScreen;
extern bool             s_slotIsStatusC0;
extern uint32_t         s_slotClaimBase;
extern uint32_t         s_grantsSeen;
extern uint32_t         s_claimsSeen;
extern unsigned long    s_lastClaimMs;
extern unsigned long    s_lastTimeFrameMs;
extern bool             s_justEndedSeek;
extern unsigned long    s_lastPoll15Ms;

extern unsigned long    s_nextBreakMs;
extern bool             s_breakAwaitingPoll;
extern unsigned long    s_breakDoneMs;
extern uint8_t          s_breakFailStreak;
extern uint8_t          s_noWaveStreak;
extern unsigned long    s_suppressBreakUntilMs;

extern ProtoStats       s_stat;

// Stan flag CD-TEXT (0 = 0x8, 1 = 0xB, 2 = 0xA), zdefiniowany w UnilinkDisplayText.cpp.
extern uint8_t          s_textFlagState;

// --- UnilinkFramesTx.cpp ---
void       buildDeviceInfo(uint8_t addr, uint8_t* f);
uint8_t    discFlagsNibble();
DisplayKey keyNow();
DisplayKey keyFromC0(const uint8_t* b);
bool       screenChanged(const DisplayKey& k);
int        buildDisplayFrame(uint8_t* f, DisplayKey& key);
bool       needDisplayFrame(unsigned long now);

void enqueueFrame(uint8_t priority, const uint8_t* bytes, int len);
void enqueueShort(uint8_t rad, uint8_t cmd1, uint8_t cmd2, uint8_t prio);
void enqueueMiddle(uint8_t rad, uint8_t cmd1, uint8_t cmd2, const uint8_t* d, uint8_t prio);
void enqueueChangerRegistration();
void enqueueDiscId(uint8_t disc, bool discChangeVariant);
void onDiscChanged(uint8_t disc);
void enqueueMagazineMap();
void enqueueDiscInfo(uint8_t disc);

// --- UnilinkDisplayText.cpp ---
bool    textQueued();
void    enqueueTextEnd();
bool    enqueueTrackTextBlock(bool withEndMarker, bool force);
void    enqueueDiscTextBlock(uint8_t disc);
void    enqueueTextField8(bool isDisc, int field);
uint8_t discFromRequest(const Frame& fr);
void    resetCdTextCache();
void    serviceCdText(unsigned long now);

// --- UnilinkScheduler.cpp ---
void clearPendingTx();
void loadDisplaySlot(unsigned long now);
void onTrackNavigated(unsigned long now);
void trackGrants(unsigned long now);
void scheduleTx(unsigned long now);

} // namespace detail
} // namespace UnilinkProtocol

#endif // UNILINK_PROTOCOL_INTERNAL_H
