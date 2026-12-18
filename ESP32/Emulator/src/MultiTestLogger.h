#ifndef MULTI_TEST_LOGGER_H
#define MULTI_TEST_LOGGER_H

// =============================================================================
// MultiTestLogger — TYMCZASOWY, LATWO USUWALNY logger testowy dla 2 zmieniarek
// =============================================================================
// Rejestruje pelny ruch magistrali (RX/TX/FIX/CUT/BAD) i zdarzenia sesji
// (ANYONE, APPOINT + maska, rejestracja, pingi, F0, komendy, STAT, BUS_ON)
// od pierwszej milisekundy po starcie w buforze PSRAM (256 KB), a nastepnie
// dopisuje go na pendrive USB do /MultiLogs/boot_NNNNN.txt (kolejny numer
// przy kazdym uruchomieniu, rotacja do 20 plikow).
//
// Aby calkowicie usunac po testach:
//   1) ustaw `#define ENABLE_MULTI_TEST_LOGGER 0` w Config.h (lub usun wywolania)
//   2) usun pliki MultiTestLogger.h i MultiTestLogger.cpp
// =============================================================================

#include "Config.h"
#include <stdint.h>

namespace MultiTestLogger {

#if ENABLE_MULTI_TEST_LOGGER

void begin();
void logFrame(const char* tag, const uint8_t* data, int len);
void logEvent(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void service(bool busActive, bool safeWindow);
void flushNow();

#else

inline void begin() {}
inline void logFrame(const char*, const uint8_t*, int) {}
inline void logEvent(const char*, ...) {}
inline void service(bool, bool) {}
inline void flushNow() {}

#endif

} // namespace MultiTestLogger

#endif // MULTI_TEST_LOGGER_H
