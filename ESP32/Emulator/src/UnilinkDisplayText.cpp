// =============================================================================
// UnilinkDisplayText.cpp — obsługa CD-Text (CDX-M670 0xD2/0xDA/0xD7 + 0xC9/0xD9)
// =============================================================================
#include "UnilinkProtocolInternal.h"
#include "AudioPlayer.h"
#include "CdText.h"
#include "Config.h"
#include "Diagnostics.h"
#include "UnilinkFrame.h"

namespace UnilinkProtocol {
namespace detail {

namespace {

constexpr int TEXT_SLOTS = 8;   // CMD2 + D1..D7

void trackTextNow(uint8_t unit, char* out, size_t len)
{
    const RepeatMode rep = CdChanger::repeatMode(unit);
    if (Diagnostics::hasError() && rep == RepeatMode::Off) {
        snprintf(out, len, "%s", Diagnostics::getErrorString());
    } else if (rep == RepeatMode::One) {
        snprintf(out, len, "%lu mBar", 1500UL + ((millis() / 500) % 11) * 100UL);
    } else if (rep == RepeatMode::All) {
        snprintf(out, len, "%lu mg", (unsigned long)((millis() / 500) % 54));
    } else {
        audioGetTrackName(unit, CdChanger::disk(unit), CdChanger::track(unit), out, len);
    }
}

void discTextFor(uint8_t unit, uint8_t disc, char* out, size_t len)
{
    const RepeatMode rep = CdChanger::repeatMode(unit);
    if (Diagnostics::hasError() && rep == RepeatMode::Off) {
        snprintf(out, len, "%s", Diagnostics::getErrorDiscName());
    } else if (rep != RepeatMode::Off) {
        snprintf(out, len, "OBD");
    } else {
        audioGetDiscName(unit, disc, out, len);
    }
}

int buildTextSegment(const char* name, int offset, bool last, uint8_t* slots)
{
    for (int i = 0; i < TEXT_SLOTS; ++i) slots[i] = 0x00;
    int used = 0;
    while (used < 6 && name[offset + used] != '\0') {
        slots[used] = (uint8_t)name[offset + used];
        used++;
    }
    if (last) {
        slots[6] = 0x00;
        slots[7] = 0x01;
    } else {
        slots[6] = 0x02;
        slots[7] = 0x00;
    }
    return used;
}

void enqueueTextFrame(uint8_t unit, uint8_t cmd1, const uint8_t* slots, uint8_t d8, uint8_t d9 = 0x10)
{
    uint8_t f[16];
    f[0] = 0x70;
    f[1] = s_units[unit].myAddr;
    f[2] = cmd1;
    f[3] = slots[0];
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    for (int i = 1; i < TEXT_SLOTS; ++i) f[4 + i] = slots[i];
    f[12] = d8;
    f[13] = d9;
    f[14] = UnilinkFrame::parity2(f[4], &f[5], 9);
    f[15] = 0x00;
    enqueueFrame(unit, Tx::PRIO_CD_TEXT, f, sizeof(f));
}

void enqueueTextNameSanitized(uint8_t unit, uint8_t cmd1, const char* saneName, uint8_t d8)
{
    char trimmed[64];
    int total = 0;
    while (saneName[total] != '\0' && total < CDTEXT_D2_MAX_CHARS && total < (int)sizeof(trimmed) - 1) {
        trimmed[total] = saneName[total];
        total++;
    }
    trimmed[total] = '\0';

    uint8_t slots[TEXT_SLOTS];
    if (total == 0) {
        buildTextSegment(trimmed, 0, false, slots);
        enqueueTextFrame(unit, cmd1, slots, d8);
        return;
    }
    int offset = 0;
    while ((total - offset) > 6) {
        offset += buildTextSegment(trimmed, offset, false, slots);
        enqueueTextFrame(unit, cmd1, slots, d8);
    }
    buildTextSegment(trimmed, offset, true, slots);
    enqueueTextFrame(unit, cmd1, slots, d8);
}

void enqueueTextName(uint8_t unit, uint8_t cmd1, const char* rawName, uint8_t d8, bool stripTrackPrefix = true)
{
    char sane[64];
    CdText::sanitizeAscii(rawName, sane, sizeof(sane), stripTrackPrefix);
    enqueueTextNameSanitized(unit, cmd1, sane, d8);
}

void enqueueDiscIndicator(uint8_t unit, uint8_t disc)
{
    char raw[64];
    discTextFor(unit, disc, raw, sizeof(raw));
    char sane[64];
    CdText::sanitizeAscii(raw, sane, sizeof(sane), /*stripTrackPrefix=*/false);
    if (sane[0] == '\0') {
        uint8_t slots[TEXT_SLOTS] = {};
        slots[6] = 0x02;
        slots[7] = 0x00;
        enqueueTextFrame(unit, 0xDA, slots, (uint8_t)(disc & 0x0F));
        return;
    }
    enqueueTextNameSanitized(unit, 0xDA, sane, (uint8_t)(disc & 0x0F));
}

bool enqueueTrackTextOnly(uint8_t unit)
{
    if (textQueued(unit)) s_units[unit].txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    char raw[64];
    trackTextNow(unit, raw, sizeof(raw));
    enqueueTextName(unit, 0xD2, raw, UnilinkFrame::encodeBcdFpad(CdChanger::track(unit)));
    enqueueTextEnd(unit);
    return true;
}

} // namespace

bool textQueued(uint8_t unit)
{
    if (unit >= NUM_CHANGERS) return false;
    return s_units[unit].txQueue.countPriority(Tx::PRIO_CD_TEXT) > 0;
}

void enqueueTextEnd(uint8_t unit)
{
    if (unit >= NUM_CHANGERS) return;
    const uint8_t slots[TEXT_SLOTS] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00 };
    enqueueTextFrame(unit, 0xD7, slots, 0x00, 0x1C);
}

bool enqueueTrackTextBlock(uint8_t unit, bool withEndMarker, bool force)
{
    if (unit >= NUM_CHANGERS) return false;
    if (textQueued(unit)) {
        if (!force) return false;
        s_units[unit].txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    }
    char raw[64];
    trackTextNow(unit, raw, sizeof(raw));
    enqueueTextName(unit, 0xD2, raw, UnilinkFrame::encodeBcdFpad(CdChanger::track(unit)));
    enqueueDiscIndicator(unit, CdChanger::disk(unit));
    if (withEndMarker) enqueueTextEnd(unit);
    return true;
}

void enqueueDiscTextBlock(uint8_t unit, uint8_t disc)
{
    if (unit >= NUM_CHANGERS) return;
    if (textQueued(unit)) s_units[unit].txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    enqueueDiscIndicator(unit, disc);
    enqueueTextEnd(unit);
}

void enqueueTextField8(uint8_t unit, bool isDisc, int field)
{
    if (unit >= NUM_CHANGERS || field < 0 || field > CdText::MAX_FIELD) return;
    char raw[64];
    if (isDisc) discTextFor(unit, CdChanger::disk(unit), raw, sizeof(raw));
    else        trackTextNow(unit, raw, sizeof(raw));
    char name[64];
    CdText::sanitizeAscii(raw, name, sizeof(name), !isDisc);
    if (!CdText::fieldExists(name, field, CdText::FIELD8_CHARS)) return;

    uint8_t chars[CdText::FIELD8_CHARS];
    CdText::buildField8(name, field, chars);
    uint8_t f[16];
    f[0] = 0x70;
    f[1] = s_units[unit].myAddr;
    f[2] = CdText::commandForField(field, isDisc);
    f[3] = chars[0];
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    for (int i = 1; i < CdText::FIELD8_CHARS; ++i) f[4 + i] = chars[i];
    f[12] = 0x00;
    f[13] = (uint8_t)field;
    f[14] = UnilinkFrame::parity2(f[4], &f[5], 9);
    f[15] = 0x00;
    enqueueFrame(unit, Tx::PRIO_CD_TEXT, f, sizeof(f));
}

uint8_t discFromRequest(uint8_t unit, const Frame& fr)
{
    uint8_t disc = CdChanger::disk(unit);
    if (fr.len >= 11 && fr.data[5] != 0x00) {
        const uint8_t d1 = fr.data[5];
        const uint8_t cand = ((d1 & 0xF0) == 0xF0) ? UnilinkFrame::discNibbleToNumber(d1) : d1;
        if (cand >= 1 && cand <= MAX_DISC) disc = cand;
    }
    return disc;
}

void resetCdTextCache(uint8_t unit)
{
    if (unit >= NUM_CHANGERS) return;
    VirtualUnit& u = s_units[unit];
    u.textSentDisc   = 0;
    u.textSentTrack  = 0;
    u.textSentRepeat = RepeatMode::Off;
    u.textSentError  = (Diagnostics::SystemError)255;
    u.textFlagState  = 0;
    u.textPassSent   = 0;
}

void serviceCdText(uint8_t unit, unsigned long now)
{
    if (unit >= NUM_CHANGERS) return;
    VirtualUnit& u = s_units[unit];
    if (!u.appointed || !u.selected || u.displayYielded) return;
    const MechState ms = CdChanger::mechState(unit);
    if (ms == MechState::Init || ms == MechState::Idle) return;
    if (ms == MechState::Seeking) {
        u.wasSeeking = true;
        return;
    }
    if (u.wasSeeking) {
        u.wasSeeking = false;
    }

    const uint8_t disc   = CdChanger::disk(unit);
    const uint8_t track  = CdChanger::track(unit);
    const RepeatMode rep = CdChanger::repeatMode(unit);
    const Diagnostics::SystemError err = Diagnostics::getError();

    const bool changed = (disc != u.textSentDisc || track != u.textSentTrack ||
                          rep != u.textSentRepeat || err != u.textSentError);
    if (changed) {
        u.textSentDisc   = disc;
        u.textSentTrack  = track;
        u.textSentRepeat = rep;
        u.textSentError  = err;
        u.textFlagState  = 0;
        u.textPassSent   = 0;
    }

    if (ms != MechState::Playing) return;
    if (!u.shown.valid || u.shown.status != 0x00 || u.shown.seconds == 0xFF) return;
    if (u.shown.disc != disc || u.shown.track != track) return;

    if (u.textPassSent == 0 && u.shown.flags == 0x08) {
        if (!enqueueTrackTextBlock(unit, false, true)) return;
        u.textPassSent  = 1;
        u.textFlagState = 1;
        char name[64];
        char discName[64];
        trackTextNow(unit, name, sizeof(name));
        discTextFor(unit, disc, discName, sizeof(discName));
        Serial.printf(">> ZM%u CD-TEXT: CD%u TR%u plyta=\"%s\" utwor=\"%s\"\n",
                      (unsigned)(unit + 1), disc, track, discName, name);
        return;
    }

    if (u.textPassSent == 1 && u.shown.flags == 0x0B && !textQueued(unit)) {
        if (!enqueueTrackTextBlock(unit, true, true)) return;
        u.textPassSent  = 2;
        u.textFlagState = 2;
        return;
    }

    if (u.textPassSent >= 2 && rep != RepeatMode::Off && now - u.lastObdMs >= OBD_UPDATE_INTERVAL_MS) {
        u.lastObdMs = now;
        enqueueTrackTextOnly(unit);
    }
}

} // namespace detail
} // namespace UnilinkProtocol
