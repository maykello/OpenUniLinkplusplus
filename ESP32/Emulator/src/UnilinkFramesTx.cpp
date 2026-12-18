// =============================================================================
// UnilinkFramesTx.cpp — budowanie ramek statusu, ekranu, magazynka i DiscID
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "AudioPlayer.h"
#include "Config.h"
#include "Diagnostics.h"
#include "Magazine.h"
#include "UnilinkFrame.h"

namespace UnilinkProtocol {
namespace detail {

namespace {

uint8_t decodeFpad(uint8_t v)
{
    return ((v & 0xF0) == 0xF0) ? (uint8_t)(v & 0x0F) : UnilinkFrame::decodeBcd(v);
}

// 0xC0 — pelny status, 1:1 ze sniffu CDX-M670:
//   70 3X C0 00 P1 00 00 00 00 30 F1 F0 00 88 P2 00   (gra, TR1 0:00, CD8)
//   77 3X C0 20 P1 00 00 00 00 30 F2 FF FF 88 P2 00   (zmiana utworu, czas nieznany)
//   77 3X C0 40 P1 00 00 00 00 00 F1 F0 00 81 P2 00   (zmiana plyty)
void buildStatusC0(uint8_t unit, uint8_t* f)
{
    const VirtualUnit& u = s_units[unit];
    const MechState ms   = CdChanger::mechState(unit);
    const uint8_t   disc = CdChanger::disk(unit);
    const bool timeKnown    = (ms == MechState::Playing || ms == MechState::Seeking);
    const bool discPresent  = (audioGetTrackCount(unit, disc) > 0) || Diagnostics::hasError();
    const bool changingDisc = (ms == MechState::LoadingTrack);

    f[0]  = (ms == MechState::ChangedCd || ms == MechState::LoadingTrack) ? 0x77 : 0x70;
    f[1]  = u.myAddr;
    f[2]  = 0xC0;
    f[3]  = UnilinkFrame::statusByte(ms);
    f[4]  = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5]  = 0x00;
    f[6]  = 0x00;
    f[7]  = 0x00;
    f[8]  = 0x00;
    f[9]  = (!changingDisc && discPresent) ? 0x30 : 0x00;
    f[10] = UnilinkFrame::encodeBcdFpad(CdChanger::track(unit));
    f[11] = timeKnown ? UnilinkFrame::encodeBcdFpad(CdChanger::minutes(unit))
                      : (changingDisc ? 0xF0 : 0xFF);
    f[12] = timeKnown ? UnilinkFrame::encodeBcd(CdChanger::seconds(unit))
                      : (changingDisc ? 0x00 : 0xFF);
    f[13] = UnilinkFrame::discHighNibble(disc, changingDisc ? (discPresent ? 0x01 : 0x00) : discFlagsNibble(unit));
    f[14] = UnilinkFrame::parity2(f[4], &f[5], 9);
    f[15] = 0x00;
}

// 0x90 — czas odtwarzania wysylany co sekunde: 70 3X 90 30 P1 F1 F0 05 8A P2 00
void buildTimeTick90(uint8_t unit, uint8_t* f)
{
    const VirtualUnit& u = s_units[unit];
    f[0]  = 0x70;
    f[1]  = u.myAddr;
    f[2]  = 0x90;
    f[3]  = 0x30;
    f[4]  = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5]  = UnilinkFrame::encodeBcdFpad(CdChanger::track(unit));
    f[6]  = UnilinkFrame::encodeBcdFpad(CdChanger::minutes(unit));
    f[7]  = UnilinkFrame::encodeBcd(CdChanger::seconds(unit));
    f[8]  = UnilinkFrame::discHighNibble(CdChanger::disk(unit), discFlagsNibble(unit));
    f[9]  = UnilinkFrame::parity2(f[4], &f[5], 4);
    f[10] = 0x00;
}

// 0x8E — ekran zmieniarki w spoczynku: 70 3X 8E 80 P1 90 00 00 A0 P2 00
void buildIdle8E(uint8_t unit, uint8_t* f)
{
    const VirtualUnit& u = s_units[unit];
    f[0]  = 0x70;
    f[1]  = u.myAddr;
    f[2]  = 0x8E;
    f[3]  = 0x80;
    f[4]  = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5]  = 0x90;
    f[6]  = 0x00;
    f[7]  = 0x00;
    f[8]  = UnilinkFrame::discHighNibble(CdChanger::disk(unit), 0x00);
    f[9]  = UnilinkFrame::parity2(f[4], &f[5], 4);
    f[10] = 0x00;
}

} // namespace

// Odpowiedz na ANYONE? zanim radio przydzieli adres (sniff OE):
//   10 30 8C D0 9C 05 A8 1F A3 0B 00
// Na appoint ta sama ramka z przydzielonym adresem; D1 dobrane tak, by Parity2
// zawsze wynosilo 0x0B (np. 10 31 8C D0 9D 04 A8 1F A3 0B 00,
//                       10 32 8C D0 9E 03 A8 1F A3 0B 00).
void buildDeviceInfo(uint8_t addr, uint8_t* f)
{
    f[0] = ADDR_MASTER;
    f[1] = addr;
    f[2] = 0x8C;
    f[3] = 0xD0;
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5] = (uint8_t)(0xA1 - f[4]);
    f[6] = 0xA8;
    f[7] = 0x1F;
    f[8] = 0xA3;
    f[9] = UnilinkFrame::parity2(f[4], &f[5], 4);
    f[10] = 0x00;
}

uint8_t discFlagsNibble(uint8_t unit)
{
    const VirtualUnit& u = s_units[unit];
    if (audioGetTrackCount(unit, CdChanger::disk(unit)) == 0 && !Diagnostics::hasError()) return 0x00;
    uint8_t flags = 0x08;
    if (u.textFlagState >= 1) flags |= 0x02;
    if (u.textFlagState == 1) flags |= 0x01;
    return flags;
}

DisplayKey keyNow(uint8_t unit)
{
    DisplayKey k;
    const MechState ms   = CdChanger::mechState(unit);
    const bool timeKnown = (ms == MechState::Playing || ms == MechState::Seeking);
    k.disc    = CdChanger::disk(unit);
    k.track   = CdChanger::track(unit);
    k.status  = UnilinkFrame::statusByte(ms);
    k.minutes = timeKnown ? CdChanger::minutes(unit) : 0xFF;
    k.seconds = timeKnown ? CdChanger::seconds(unit) : 0xFF;
    k.flags   = discFlagsNibble(unit);
    k.valid   = true;
    return k;
}

DisplayKey keyFromC0(const uint8_t* b)
{
    DisplayKey k;
    k.status  = b[3];
    k.track   = decodeFpad(b[10]);
    k.minutes = (b[11] == 0xFF) ? 0xFF : decodeFpad(b[11]);
    k.seconds = (b[12] == 0xFF) ? 0xFF : UnilinkFrame::decodeBcd(b[12]);
    k.disc    = (uint8_t)(b[13] >> 4);
    k.flags   = (uint8_t)(b[13] & 0x0F);
    k.valid   = true;
    return k;
}

bool screenChanged(uint8_t unit, const DisplayKey& k)
{
    const VirtualUnit& u = s_units[unit];
    if (!u.shown.valid) return true;
    if (k.disc != u.shown.disc || k.track != u.shown.track || k.status != u.shown.status) return true;
    if (k.status == 0x00 && u.shown.seconds == 0xFF && k.seconds != 0xFF) return true;
    if (k.status == 0x00 && !CdChanger::isSeeking(unit) && !textQueued(unit) && k.flags != u.shown.flags) return true;
    return false;
}

int buildDisplayFrame(uint8_t unit, uint8_t* f, DisplayKey& key)
{
    key = keyNow(unit);
    const MechState ms = CdChanger::mechState(unit);
    if (ms == MechState::Idle || ms == MechState::Init) {
        buildIdle8E(unit, f);
        key.minutes = 0xFF;
        key.seconds = 0xFF;
        return 11;
    }
    if (!CdChanger::isSeeking(unit) &&
        (screenChanged(unit, key) || ms == MechState::LoadingTrack || ms == MechState::ChangedCd)) {
        buildStatusC0(unit, f);
        key = keyFromC0(f);
        return 16;
    }
    buildTimeTick90(unit, f);
    return 11;
}

bool needDisplayFrame(uint8_t unit, unsigned long now)
{
    const VirtualUnit& u = s_units[unit];
    if (!u.selected || u.displayYielded) return false;
    const MechState ms = CdChanger::mechState(unit);
    if (ms == MechState::Init) return false;
    if (ms == MechState::Idle) {
        return !u.shown.valid || u.shown.status != 0x80;
    }
    const DisplayKey k = keyNow(unit);
    if (!CdChanger::isSeeking(unit) && screenChanged(unit, k)) return true;
    if (ms == MechState::Playing || ms == MechState::Seeking) {
        if (u.justEndedSeek) return true;
        if (k.minutes != u.shown.minutes || k.seconds != u.shown.seconds) {
            const unsigned long minGap = (ms == MechState::Seeking) ? SEEK_TICK_MIN_MS : TIME_TICK_MIN_MS;
            return (now - u.lastTimeFrameMs) >= minGap;
        }
    }
    return false;
}

void enqueueFrame(uint8_t unit, uint8_t priority, const uint8_t* bytes, int len)
{
    if (unit >= NUM_CHANGERS || bytes == nullptr || len <= 0) return;
    if (len > Tx::TX_ITEM_MAX_BYTES) len = Tx::TX_ITEM_MAX_BYTES;
    s_units[unit].txQueue.enqueue(priority, bytes, (uint8_t)len);
}

void enqueueShort(uint8_t unit, uint8_t rad, uint8_t cmd1, uint8_t cmd2, uint8_t prio)
{
    if (unit >= NUM_CHANGERS) return;
    uint8_t f[6];
    f[0] = rad;
    f[1] = s_units[unit].myAddr;
    f[2] = cmd1;
    f[3] = cmd2;
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5] = 0x00;
    enqueueFrame(unit, prio, f, sizeof(f));
}

void enqueueMiddle(uint8_t unit, uint8_t rad, uint8_t cmd1, uint8_t cmd2, const uint8_t* d, uint8_t prio)
{
    if (unit >= NUM_CHANGERS) return;
    uint8_t f[11];
    f[0]  = rad;
    f[1]  = s_units[unit].myAddr;
    f[2]  = cmd1;
    f[3]  = cmd2;
    f[4]  = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    f[5]  = d[0];
    f[6]  = d[1];
    f[7]  = d[2];
    f[8]  = d[3];
    f[9]  = UnilinkFrame::parity2(f[4], &f[5], 4);
    f[10] = 0x00;
    enqueueFrame(unit, prio, f, sizeof(f));
}

void enqueueChangerRegistration(uint8_t unit)
{
    // Rejestracja w zarządcy grupy zmieniarek (ADDR_GROUP_CD = 0x30):
    //   30 3X 70 A0 P1 00 (możliwości: CD changer, CD-TEXT)
    //   30 3X 70 10 P1 00 (gotowość: napęd online)
    enqueueShort(unit, ADDR_GROUP_CD, 0x70, 0xA0, Tx::PRIO_STATUS);
    enqueueShort(unit, ADDR_GROUP_CD, 0x70, 0x10, Tx::PRIO_STATUS);
}

void enqueueDiscId(uint8_t unit, uint8_t disc, bool discChangeVariant)
{
    if (unit >= NUM_CHANGERS) return;
    uint8_t d[Magazine::DISC_ID_DATA_LEN];
    uint8_t cmd2 = 0x00;
    Magazine::buildDiscId(unit, disc, discChangeVariant, cmd2, d);
    uint8_t f[16];
    f[0] = ADDR_MASTER;
    f[1] = s_units[unit].myAddr;
    f[2] = discChangeVariant ? 0xD5 : 0xC5;
    f[3] = cmd2;
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    for (int i = 0; i < Magazine::DISC_ID_DATA_LEN; ++i) f[5 + i] = d[i];
    f[14] = UnilinkFrame::parity2(f[4], &f[5], Magazine::DISC_ID_DATA_LEN);
    f[15] = 0x00;
    enqueueFrame(unit, Tx::PRIO_DISC_ID, f, sizeof(f));
}

void onDiscChanged(uint8_t unit, uint8_t disc)
{
    if (unit >= NUM_CHANGERS) return;
    const bool present = audioGetTrackCount(unit, disc) > 0 || Diagnostics::hasError();
    const uint8_t d[4] = { 0x00, 0x00, 0x00,
                           UnilinkFrame::discHighNibble(disc, present ? 0x08 : 0x00) };
    enqueueMiddle(unit, 0x90, 0x9C, 0x00, d, Tx::PRIO_STATUS);
    enqueueDiscId(unit, disc, true);
}

void enqueueMagazineMap(uint8_t unit)
{
    if (unit >= NUM_CHANGERS) return;
    const uint16_t pm = Magazine::presenceMap(unit);
    const uint8_t d[4] = {
        Magazine::magazineD1FromMap(pm), 0x00, 0x00,
        UnilinkFrame::discHighNibble(CdChanger::disk(unit), MAX_DISC),
    };
    enqueueMiddle(unit, 0x70, 0x95, Magazine::magazineCmd2FromMap(pm), d, Tx::PRIO_MAGAZINE);
}

void enqueueDiscInfo(uint8_t unit, uint8_t disc)
{
    if (unit >= NUM_CHANGERS) return;
    uint8_t d[Magazine::DISC_INFO_DATA_LEN];
    Magazine::buildDiscInfo(unit, disc, d);
    enqueueMiddle(unit, 0x70, 0x97, 0x01, d, Tx::PRIO_MAGAZINE);
}

} // namespace detail
} // namespace UnilinkProtocol
