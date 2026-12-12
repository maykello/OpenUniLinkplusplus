#ifndef UNILINK_FRAME_H
#define UNILINK_FRAME_H

#include <stdint.h>
#include <stddef.h>

// =============================================================================
// UnilinkFrame — kodowanie i walidacja ramek Sony UniLink (bez zależności od Arduino)
// =============================================================================
//   short  (6B):  RAD TAD CMD1 CMD2 Parity1 0
//   middle (11B): RAD TAD CMD1 CMD2 Parity1 D1..D4 Parity2 0
//   long   (16B): RAD TAD CMD1 CMD2 Parity1 D1..D9 Parity2 0
//   Parity1 = (RAD + TAD + CMD1 + CMD2) mod 256
//   Parity2 = (Parity1 + suma D1..Dn) mod 256
// =============================================================================

namespace UnilinkFrame {

enum class MechState : uint8_t {
    Init,
    Idle,
    Changing,
    ChangedCd,
    LoadingTrack,
    Playing,
    Seeking,
    Ejecting,
};

// Mapowanie stanu mechanizmu na bajt statusu UniLink (PONG / ramka 0xC0).
uint8_t statusByte(MechState s);

enum class FrameSize : uint8_t { Short = 6, Middle = 11, Long = 16 };

// CMD1 < 0x80 -> Short (6), 0x80..0xBF -> Middle (11), >= 0xC0 -> Long (16).
FrameSize sizeFromCmd1(uint8_t cmd1);
int       lengthFromCmd1(uint8_t cmd1);

uint8_t parity1(uint8_t rad, uint8_t tad, uint8_t cmd1, uint8_t cmd2);
uint8_t parity2(uint8_t parity1, const uint8_t* data, int dataLen);

enum class ValidateResult : uint8_t { Ok, BadLength, BadParity1, BadParity2, BadEnd };
ValidateResult validate(const uint8_t* frame, int len);

uint8_t encodeDiscNibble(uint8_t discNumber);   // 1 -> 0xF1
uint8_t discNibbleToNumber(uint8_t encoded);    // 0xF1 -> 1

// Numer plyty w gornym nibblu + flagi stanu/nazwy w dolnym (np. CD8 -> 0x88/0x8A/0x8B).
uint8_t discHighNibble(uint8_t discNumber, uint8_t flags);

uint8_t encodeBcd(uint8_t value);               // 59 -> 0x59, 7 -> 0x07
uint8_t decodeBcd(uint8_t bcd);                 // 0x59 -> 59
uint8_t encodeBcdFpad(uint8_t value);           // 7 -> 0xF7, 12 -> 0x12

// Ramka ikon trybow 0x94 (middle, D1..D4):
//   D1 lo = REPEAT (0x08 OFF, 0x09 REP-1, 0x0A REP-2)
//   D1 hi = INTRO  (0x20 OFF, 0x30 ON)
//   D2    = SHUFFLE (0x80 OFF, 0xD0 SHUF-1)
//   D3    = BANK    (0x80 OFF), D4 = 0x00
constexpr int ICON_DATA_LEN = 4;

void encodeIconData(uint8_t repeatMode, bool shuffle, bool intro, uint8_t* out);
void decodeIconData(const uint8_t* data, uint8_t& repeatMode, bool& shuffle, bool& intro);

} // namespace UnilinkFrame

#endif // UNILINK_FRAME_H
