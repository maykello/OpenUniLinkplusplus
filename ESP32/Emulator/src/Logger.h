#ifndef LOGGER_H
#define LOGGER_H

#include <Arduino.h>

// =============================================================================
// Logger — wyjście diagnostyczne UART + czarna skrzynka (.noinit) + CrashLog
// =============================================================================
// Zapisuje logi na port szeregowy oraz do bufora kołowego w sekcji .noinit
// (przeżywającego restart po panic/WDT). W razie awarii zamraża migawkę w RAM
// i zrzuca ją na pendrive USB (/CrashLogs/crash_NNNNN.txt).
// =============================================================================

class LoggerClass : public Print {
public:
    void begin(unsigned long baud = 921600);

    virtual size_t write(uint8_t c) override;
    virtual size_t write(const uint8_t *buffer, size_t size) override;
    virtual void flush() override;

    // Zamiast Print::printf: tamten dla linii > 63 znakow robi malloc. Alokator
    // IDF przeszukuje liste wolnych blokow z wylaczonymi przerwaniami, co
    // opoznia przerwanie zegara magistrali (ten sam rdzen). Dluzsze linie sa obcinane.
    size_t printf(const char *format, ...) __attribute__((format(printf, 2, 3)));

    // Zapisz crash log na pendrive (surowe ramki + logi tekstowe).
    // reason: krotki opis powodu zrzutu (np. "RADIO TIMEOUT", "SYSTEM RESET").
    void dumpCrashLog(const char* reason = nullptr);

    // Błyskawiczna migawka w RAM (128 ramek magistrali + 8KB logów ze STAT)
    // bez blokowania pętli głównej i zapisu na dysk.
    void captureCrashSnapshot(const char* reason);
    bool hasCrashSnapshot() const;
    void clearCrashSnapshot();

    static constexpr size_t BLACKBOX_SIZE = 8192;

private:
    // Czarna skrzynka (ostatnie ~8KB logow) lezy w .noinit w Logger.cpp —
    // po restarcie panic/WDT begin() przenosi ja do migawki crash logu.
    void restoreBlackbox();
};

extern LoggerClass Logger;

#endif // LOGGER_H
