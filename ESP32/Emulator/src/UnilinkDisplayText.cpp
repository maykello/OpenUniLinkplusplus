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

// Nibbel flag przy numerze plyty (D4 w 0x90, D9 w 0xC0). Pelny cykl w sniffie
// prawdziwej zmieniarki (CD8):
//   etap 0 -> 0x8 (0x88): start utworu, wysylane pierwsze C0 i pierwszy blok D2+DA
//   etap 1 -> 0xB (0x8B): wysylane drugie C0 i powtorzony blok D2+DA+D7
//   etap 2 -> 0xA (0x8A): wysylane trzecie C0, po ktorym ekran (0x71) prosi o 84 D7
uint8_t s_textFlagState = 0;   // 0 = 0x8, 1 = 0xB, 2 = 0xA

namespace {

constexpr int TEXT_SLOTS = 8;   // CMD2 + D1..D7

uint8_t                  s_textPassSent   = 0;   // 0 = nic, 1 = pass 1 (0x8), 2 = pass 2 (0xB)
uint8_t                  s_textSentDisc   = 0;
uint8_t                  s_textSentTrack  = 0;
RepeatMode               s_textSentRepeat = RepeatMode::Off;
Diagnostics::SystemError s_textSentError  = Diagnostics::SystemError::None;
bool                     s_wasSeeking     = false;
unsigned long            s_lastObdMs      = 0;

void trackTextNow(char* out, size_t len)
{
    const RepeatMode rep = CdChanger::repeatMode();
    if (Diagnostics::hasError() && rep == RepeatMode::Off) {
        snprintf(out, len, "%s", Diagnostics::getErrorString());
    } else if (rep == RepeatMode::One) {
        snprintf(out, len, "%lu mBar", 1500UL + ((millis() / 500) % 11) * 100UL);
    } else if (rep == RepeatMode::All) {
        snprintf(out, len, "%lu mg", (unsigned long)((millis() / 500) % 54));
    } else {
        audioGetTrackName(CdChanger::disk(), CdChanger::track(), out, len);
    }
}

void discTextFor(uint8_t disc, char* out, size_t len)
{
    const RepeatMode rep = CdChanger::repeatMode();
    if (Diagnostics::hasError() && rep == RepeatMode::Off) {
        snprintf(out, len, "%s", Diagnostics::getErrorDiscName());
    } else if (rep != RepeatMode::Off) {
        snprintf(out, len, "OBD");
    } else {
        audioGetDiscName(disc, out, len);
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

void enqueueTextFrame(uint8_t cmd1, const uint8_t* slots, uint8_t d8, uint8_t d9 = 0x10)
{
    uint8_t f[16];
    f[0] = 0x70;
    f[1] = s_myAddr;
    f[2] = cmd1;
    f[3] = slots[0];
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    for (int i = 1; i < TEXT_SLOTS; ++i) f[4 + i] = slots[i];
    f[12] = d8;
    f[13] = d9;
    f[14] = UnilinkFrame::parity2(f[4], &f[5], 9);
    f[15] = 0x00;
    enqueueFrame(Tx::PRIO_CD_TEXT, f, sizeof(f));
}

void enqueueTextNameSanitized(uint8_t cmd1, const char* saneName, uint8_t d8)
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
        enqueueTextFrame(cmd1, slots, d8);
        return;
    }
    // Dla 1..6 znakow: jedna ramka z markerem konca (00 01), bez pustej drugiej ramki.
    // Dla 7..12 znakow: segmenty po 6 znakow z (02 00), a ostatni z (00 01).
    int offset = 0;
    while ((total - offset) > 6) {
        offset += buildTextSegment(trimmed, offset, false, slots);
        enqueueTextFrame(cmd1, slots, d8);
    }
    buildTextSegment(trimmed, offset, true, slots);
    enqueueTextFrame(cmd1, slots, d8);
}

void enqueueTextName(uint8_t cmd1, const char* rawName, uint8_t d8, bool stripTrackPrefix = true)
{
    char sane[64];
    CdText::sanitizeAscii(rawName, sane, sizeof(sane), stripTrackPrefix);
    enqueueTextNameSanitized(cmd1, sane, d8);
}

void enqueueDiscIndicator(uint8_t disc)
{
    char raw[64];
    discTextFor(disc, raw, sizeof(raw));
    char sane[64];
    CdText::sanitizeAscii(raw, sane, sizeof(sane), /*stripTrackPrefix=*/false);
    if (sane[0] == '\0') {
        // OEM bez CD-TEXT: pusta DA z flagami 02 00 (jak sniff CDX-M670).
        uint8_t slots[TEXT_SLOTS] = {};
        slots[6] = 0x02;
        slots[7] = 0x00;
        enqueueTextFrame(0xDA, slots, (uint8_t)(disc & 0x0F));
        return;
    }
    enqueueTextNameSanitized(0xDA, sane, (uint8_t)(disc & 0x0F));
}

bool enqueueTrackTextOnly()
{
    if (textQueued()) s_txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    char raw[64];
    trackTextNow(raw, sizeof(raw));
    enqueueTextName(0xD2, raw, UnilinkFrame::encodeBcdFpad(CdChanger::track()));
    enqueueTextEnd();
    return true;
}

} // namespace

bool textQueued()
{
    return s_txQueue.countPriority(Tx::PRIO_CD_TEXT) > 0;
}

void enqueueTextEnd()
{
    const uint8_t slots[TEXT_SLOTS] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00 };
    enqueueTextFrame(0xD7, slots, 0x00, 0x1C);
}

bool enqueueTrackTextBlock(bool withEndMarker, bool force)
{
    if (textQueued()) {
        if (!force) return false;
        s_txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    }
    char raw[64];
    trackTextNow(raw, sizeof(raw));
    enqueueTextName(0xD2, raw, UnilinkFrame::encodeBcdFpad(CdChanger::track()));
    enqueueDiscIndicator(CdChanger::disk());
    if (withEndMarker) enqueueTextEnd();
    return true;
}

void enqueueDiscTextBlock(uint8_t disc)
{
    if (textQueued()) s_txQueue.dropPriority(Tx::PRIO_CD_TEXT);
    enqueueDiscIndicator(disc);
    enqueueTextEnd();
}

void enqueueTextField8(bool isDisc, int field)
{
    if (field < 0 || field > CdText::MAX_FIELD) return;
    char raw[64];
    if (isDisc) discTextFor(CdChanger::disk(), raw, sizeof(raw));
    else        trackTextNow(raw, sizeof(raw));
    char name[64];
    CdText::sanitizeAscii(raw, name, sizeof(name), !isDisc);
    if (!CdText::fieldExists(name, field, CdText::FIELD8_CHARS)) return;

    uint8_t chars[CdText::FIELD8_CHARS];
    CdText::buildField8(name, field, chars);
    uint8_t f[16];
    f[0] = 0x70;
    f[1] = s_myAddr;
    f[2] = CdText::commandForField(field, isDisc);
    f[3] = chars[0];
    f[4] = UnilinkFrame::parity1(f[0], f[1], f[2], f[3]);
    for (int i = 1; i < CdText::FIELD8_CHARS; ++i) f[4 + i] = chars[i];
    f[12] = 0x00;
    f[13] = (uint8_t)field;
    f[14] = UnilinkFrame::parity2(f[4], &f[5], 9);
    f[15] = 0x00;
    enqueueFrame(Tx::PRIO_CD_TEXT, f, sizeof(f));
}

uint8_t discFromRequest(const Frame& fr)
{
    uint8_t disc = CdChanger::disk();
    if (fr.len >= 11 && fr.data[5] != 0x00) {
        const uint8_t d1 = fr.data[5];
        const uint8_t cand = ((d1 & 0xF0) == 0xF0) ? UnilinkFrame::discNibbleToNumber(d1) : d1;
        if (cand >= 1 && cand <= MAX_DISC) disc = cand;
    }
    return disc;
}

void resetCdTextCache()
{
    s_textSentDisc   = 0;
    s_textSentTrack  = 0;
    s_textSentRepeat = RepeatMode::Off;
    s_textSentError  = (Diagnostics::SystemError)255;
    s_textFlagState  = 0;
    s_textPassSent   = 0;
}

void serviceCdText(unsigned long now)
{
    if (!s_appointed || !s_selected || s_displayYielded) return;
    const MechState ms = CdChanger::mechState();
    if (ms == MechState::Init || ms == MechState::Idle) return;
    if (ms == MechState::Seeking) {
        s_wasSeeking = true;
        return;
    }
    if (s_wasSeeking) {
        s_wasSeeking = false;
    }

    const uint8_t disc   = CdChanger::disk();
    const uint8_t track  = CdChanger::track();
    const RepeatMode rep = CdChanger::repeatMode();
    const Diagnostics::SystemError err = Diagnostics::getError();

    const bool changed = (disc != s_textSentDisc || track != s_textSentTrack ||
                          rep != s_textSentRepeat || err != s_textSentError);
    if (changed) {
        // Nowy utwor/plyta: zaczynamy cykl flag 0x8 -> 0xB -> 0xA od stanu 0 (0x8),
        // zanim zbudowana zostanie pierwsza ramka 0xC0 0x00 dla tego utworu.
        s_textSentDisc   = disc;
        s_textSentTrack  = track;
        s_textSentRepeat = rep;
        s_textSentError  = err;
        s_textFlagState  = 0;
        s_textPassSent   = 0;
    }

    if (ms != MechState::Playing) return;
    if (!s_shown.valid || s_shown.status != 0x00 || s_shown.seconds == 0xFF) return;
    if (s_shown.disc != disc || s_shown.track != track) return;

    // 3-etapowa sekwencja OEM ze sniffu 144705.txt:
    //   1) Po dostarczeniu C0 z flaga 0x8: wyslij D2+DA i przelacz flage na 0xB (stan 1).
    //   2) Gdy kolejka D2+DA zejdzie, screenChanged() wysle C0 z flaga 0xB.
    //      Po dostarczeniu C0 z flaga 0xB: wyslij D2+DA+D7 i przelacz flage na 0xA (stan 2).
    //   3) Gdy kolejka zejdzie, screenChanged() wysle C0 z flaga 0xA (na co 0x71 odpowiada 84 D7).
    if (s_textPassSent == 0 && s_shown.flags == 0x08) {
        if (!enqueueTrackTextBlock(false, true)) return;
        s_textPassSent  = 1;
        s_textFlagState = 1; // nastepny 0xC0 po zejsciu kolejki dostanie flage 0x0B
        char name[64];
        char discName[64];
        trackTextNow(name, sizeof(name));
        discTextFor(disc, discName, sizeof(discName));
        Serial.printf(">> CD-TEXT: CD%u TR%u plyta=\"%s\" utwor=\"%s\"\n",
                      disc, track, discName, name);
        return;
    }

    if (s_textPassSent == 1 && s_shown.flags == 0x0B && !textQueued()) {
        if (!enqueueTrackTextBlock(true, true)) return;
        s_textPassSent  = 2;
        s_textFlagState = 2; // nastepny 0xC0 po zejsciu kolejki dostanie flage 0x0A
        return;
    }

    if (s_textPassSent >= 2 && rep != RepeatMode::Off && now - s_lastObdMs >= OBD_UPDATE_INTERVAL_MS) {
        s_lastObdMs = now;
        enqueueTrackTextOnly();
    }
}

} // namespace detail
} // namespace UnilinkProtocol
