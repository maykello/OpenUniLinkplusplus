#ifndef MEDIA_INDEX_H
#define MEDIA_INDEX_H

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

// =============================================================================
// MediaIndex — indeks płyt i utworów na pendrive USB + cache w LittleFS
// =============================================================================
// Przechowuje posortowane nazwy katalogów (ZM1CD01..ZM1CD14, ZM2CD01..ZM2CD14)
// i plików audio w stałych buforach alokowanych w PSRAM (podwójne buforowanie,
// zero Arduino String). Skanowanie odbywa się na Core 0 (audioTaskFunc),
// a odczyty mogą przychodzić z obu rdzeni pod krótkim spinlockiem.
// =============================================================================

namespace MediaIndex {

// Alokuje podwójny bufor indeksu (preferowany PSRAM). Wywołać raz w audioInit().
bool init();

// Oznacza indeks jako niegotowy (np. po podpięciu lub odpięciu pendrive'a).
void invalidate(bool clearPendingSave = false);

bool isReady();

// Wczytuje indeks z cache LittleFS (jeśli free_clusters się zgadzają) albo
// wykonuje pełne skanowanie katalogów ZM[n]CD[nn] na pendrive USB (Core 0).
void scanDiscs();

// Odroczony zapis indeksu do LittleFS (wywoływany przy wyłączonym radiu).
void markFreeClustersDirty();
void saveIfPending();

// Mapuje (unit [0-based], disc [1-based], track [1-based]) na pełną ścieżkę
// pliku na pendrive (np. "/ZM1CD01.ABBA/01.mp3").
bool findTrackPath(uint8_t unit, uint8_t disc, uint8_t track, char* outPath, size_t pathLen);

uint8_t  trackCount(uint8_t unit, uint8_t disc);
uint16_t unitTrackCount(uint8_t unit);
uint16_t totalTrackCount();

// Zwraca surową nazwę utworu (bez rozszerzenia) / nazwę płyty (etykietę katalogu).
size_t trackName(uint8_t unit, uint8_t disc, uint8_t track, char* out, size_t maxLen);
size_t discName(uint8_t unit, uint8_t disc, char* out, size_t maxLen);

uint8_t findNextNonEmptyDisc(uint8_t unit, uint8_t disc);
uint8_t findPrevNonEmptyDisc(uint8_t unit, uint8_t disc);

} // namespace MediaIndex

#endif // MEDIA_INDEX_H
