#ifndef MAGAZINE_H
#define MAGAZINE_H

#include <stdint.h>
#include <stddef.h>
#include "UnilinkFrame.h"

// =============================================================================
// Magazine — mapa obecności płyt (0x95), info płyty (0x97) i DiscID (0xC5/0xD5)
// =============================================================================

namespace Magazine {

constexpr int DISC_INFO_DATA_LEN = 4;
constexpr int DISC_ID_DATA_LEN   = 9;

inline uint16_t presenceMapFrom(const uint8_t* trackCounts, uint8_t numDiscs) {
    if (trackCounts == nullptr) {
        return 0;
    }
    if (numDiscs > 16) {
        numDiscs = 16;
    }
    uint16_t map = 0;
    for (uint8_t i = 0; i < numDiscs; ++i) {
        if (trackCounts[i] > 0) {
            map = static_cast<uint16_t>(map | (1u << i));
        }
    }
    return map;
}

// Sony w ramce 0x95 przeplata bity obecności płyt:
//   CMD2: bit4..7 = CD1..CD4, bit0..3 = CD5..CD8
//   D1  : bit4..7 = CD9..CD12, bit0..1 = CD13..CD14
inline uint8_t magazineCmd2FromMap(uint16_t map) {
    uint8_t cmd2 = 0;
    if (map & (1u << 0)) cmd2 |= 0x10;   // CD1
    if (map & (1u << 1)) cmd2 |= 0x20;   // CD2
    if (map & (1u << 2)) cmd2 |= 0x40;   // CD3
    if (map & (1u << 3)) cmd2 |= 0x80;   // CD4
    if (map & (1u << 4)) cmd2 |= 0x01;   // CD5
    if (map & (1u << 5)) cmd2 |= 0x02;   // CD6
    if (map & (1u << 6)) cmd2 |= 0x04;   // CD7
    if (map & (1u << 7)) cmd2 |= 0x08;   // CD8
    return cmd2;
}

inline uint8_t magazineD1FromMap(uint16_t map) {
    uint8_t d1 = 0;
    if (map & (1u << 8)) d1 |= 0x10;     // CD9
    if (map & (1u << 9)) d1 |= 0x20;     // CD10
    if (map & (1u << 10)) d1 |= 0x40;    // CD11
    if (map & (1u << 11)) d1 |= 0x80;    // CD12
    if (map & (1u << 12)) d1 |= 0x01;    // CD13
    if (map & (1u << 13)) d1 |= 0x02;    // CD14
    return d1;
}

inline uint32_t computeDiscId(uint8_t disc) {
    uint32_t h = 2166136261u;
    h = (h ^ disc) * 16777619u;
    h = (h ^ 0x5Au) * 16777619u;
    h = (h ^ (disc << 3)) * 16777619u;
    return h;
}

inline uint32_t computeDiscIdForUnit(uint8_t unit, uint8_t disc) {
    uint32_t h = computeDiscId(disc);
    if (unit != 0) {
        h = (h ^ (uint32_t)(0xA5u + unit * 17u)) * 16777619u;
    }
    return h;
}

inline uint8_t discNumberByte(uint8_t disc) {
    return UnilinkFrame::encodeDiscNibble(disc);
}

// Deterministyczny "TOC" płyty (sumaryczny czas) — radio używa go jako klucza
// Custom File, więc musi być stały per płyta i spójny między 0x97 i 0xC5/0xD5.
inline void discIdToc(uint32_t id, uint8_t& minutes, uint8_t& seconds, uint8_t& hundredths) {
    minutes    = static_cast<uint8_t>(10 + (id % 60));
    seconds    = static_cast<uint8_t>((id >> 8) % 60);
    hundredths = static_cast<uint8_t>((id >> 16) % 10);
}

// 0xC5 (skan magazynka, D4=0xF0) / 0xD5 (zmiana płyty, D4=0xF1).
inline void fillDiscIdData(uint8_t disc, uint32_t id, uint8_t trackCount,
                           bool discChangeVariant, uint8_t& cmd2, uint8_t* d) {
    uint8_t minutes = 0, seconds = 0, hundredths = 0;
    discIdToc(id, minutes, seconds, hundredths);
    cmd2 = static_cast<uint8_t>(0xA0 | (hundredths & 0x0F));
    if (d == nullptr) {
        return;
    }
    d[0] = UnilinkFrame::encodeBcd(trackCount);
    d[1] = UnilinkFrame::encodeBcd(minutes);
    d[2] = UnilinkFrame::encodeBcd(seconds);
    d[3] = discChangeVariant ? 0xF1 : 0xF0;
    d[4] = 0x00;
    d[5] = 0x00;
    d[6] = 0x00;
    d[7] = 0x00;
    d[8] = UnilinkFrame::discHighNibble(disc, 0x08);
}

// 0x97: D1=liczba utworów (BCD), D2=min, D3=sek, D4=numer płyty w górnym nibblu.
inline void buildDiscInfoData(uint8_t disc, uint8_t trackCount,
                              uint8_t minutes, uint8_t seconds, uint8_t* d) {
    if (d == nullptr) {
        return;
    }
    d[0] = UnilinkFrame::encodeBcd(trackCount);
    d[1] = UnilinkFrame::encodeBcd(minutes);
    d[2] = UnilinkFrame::encodeBcd(seconds);
    d[3] = UnilinkFrame::discHighNibble(disc, 0x00);
}

uint16_t presenceMap(uint8_t unit);
void     buildDiscInfo(uint8_t unit, uint8_t disc, uint8_t* d);
void     buildDiscId(uint8_t unit, uint8_t disc, bool discChangeVariant, uint8_t& cmd2, uint8_t* d);

} // namespace Magazine

#endif // MAGAZINE_H
