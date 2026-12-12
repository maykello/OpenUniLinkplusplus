#ifndef UNILINK_PROTOCOL_H
#define UNILINK_PROTOCOL_H

#include <Arduino.h>

// =============================================================================
// UnilinkProtocol — sesja zmieniarki CD na magistrali Sony UniLink (CDX-M670)
// =============================================================================
// Działa w dedykowanym zadaniu FreeRTOS (Core 1, priorytet 20), niezależnie od
// pętli głównej, audio i USB.
// =============================================================================

namespace UnilinkProtocol {

// Wczytuje adres z NVS i uruchamia zadanie magistrali. Wolac w setup() po
// CdChanger::begin().
void begin();

// Czy radio przydzielilo nam adres?
bool isAllocated();

// Czy radio ma nas wybranych jako zrodlo (PLAY / 18 10 F0 <nasz adres>)?
// Kasowane przez wybor innego zrodla (F0) i wylaczenie radia (87 bez bitow 0 i 1).
bool isSelected();

// Stan BUS_ON po filtracji (true = radio wlaczone).
bool busActive();

// Kolejkowanie ramek nadawanych na kolejne granty. Wolac tylko z zadania
// magistrali (CdChanger dziala w jego kontekscie).
void enqueue(uint8_t priority, const uint8_t* bytes, int len);
void enqueueModeIconsHelper(uint8_t repeatMode, bool shuffle, bool intro);

// Czy petla glowna moze teraz zapisac flash (NVS)? Zapis wstrzymuje zadanie
// magistrali, wiec robimy go tuz po naszej odpowiedzi na ping (nastepny ping
// za ~2.4 s) albo gdy radio jest wylaczone.
bool flashWriteWindow();

// Zapis przydzielonego adresu do NVS (petla glowna).
void servicePersist(bool flashWriteAllowed);
void persistNow();

} // namespace UnilinkProtocol

#endif // UNILINK_PROTOCOL_H
