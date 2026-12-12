#ifndef CD_TEXT_H
#define CD_TEXT_H

#include <stdint.h>
#include <stddef.h>

// =============================================================================
// CdText — sanityzacja ASCII i podział nazw na pola CD-TEXT
// =============================================================================
//   * Wariant 8-znakowy: pola 0..1 -> 0xC9/0xCD, pola 2..5 -> 0xD9/0xDD
//   * Wariant 0xD2 (CDX-M670): 6 znaków na ramkę, pierwszy znak w CMD2
// =============================================================================

namespace CdText {

constexpr int FIELD8_CHARS  = 8;
constexpr int FIELDD2_CHARS = 6;
constexpr int MAX_FIELD     = 5;

constexpr uint8_t CMD_TRACK_LOW  = 0xC9;
constexpr uint8_t CMD_TRACK_HIGH = 0xD9;
constexpr uint8_t CMD_DISC_LOW   = 0xCD;
constexpr uint8_t CMD_DISC_HIGH  = 0xDD;

// Zamienia polskie znaki UTF-8 na ASCII i filtruje do 0x20..0x7E.
// `stripTrackPrefix=true` obcina rozszerzenie pliku i numer utworu ("01 - ").
size_t sanitizeAscii(const char* in, char* out, size_t maxLen, bool stripTrackPrefix = true);

int    buildField8(const char* name, int field, uint8_t* outChars /*[8]*/);
int    buildFieldD2(const char* name, int field, uint8_t* outChars /*[6]*/);
bool   fieldExists(const char* name, int field, int charsPerField);
size_t reassemble(const char* name, int charsPerField, char* out, size_t maxLen);
uint8_t commandForField(int field, bool isDisc);

} // namespace CdText

#endif // CD_TEXT_H
