// =============================================================================
// AudioPlayer.cpp — dekoder audio I2S (PCM5102A) + sterowanie Core 0
// =============================================================================
#include "AudioPlayer.h"
#include "MediaIndex.h"
#include "UsbDrive.h"
#include "Config.h"
#include "Diagnostics.h"
#include "Audio.h"     // ESP32-audioI2S by schreibfaul1
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

// --- Obiekt audio (globalny singleton z biblioteki ESP32-audioI2S) ---
Audio audio;

// --- Stan wewnętrzny ---
static volatile bool scanRequestPending = false;
static volatile bool songFinishedFlag   = false;
static volatile bool isPlaying          = false;
static volatile int8_t activeAudioUnit  = -1;      // 0..NUM_CHANGERS-1, -1 = zadna
static bool          wasUsbMounted      = false;   // do wykrywania hot-plug/unplug

// Flaga "trwa zmiana utworu" — chroni przed FALSZYWYM wykryciem konca utworu.
// Gdy zmieniamy track/plyte, audio.stopSong() na chwile ustawia isRunning()=false,
// a getAudioCurrentTime() zwraca jeszcze stary czas (>0).
static volatile bool trackChanging = false;

// Flaga "utwor faktycznie ruszyl" — ustawiana gdy biblioteka zacznie dekodowac
// (audio.isRunning()==true). Kasowana przy zadaniu nowego utworu.
static volatile bool songStarted = false;

// --- Synchronizacja audio (osobny task FreeRTOS) ---
static SemaphoreHandle_t audioMutex      = NULL;
static TaskHandle_t      audioTaskHandle = NULL;

// --- Żądania asynchroniczne (Core 1 -> Core 0, nieblokujące) ---
static volatile bool     playRequestPending  = false;
static char              playRequestPath[192];
static volatile uint32_t playRequestStartSec = 0;

static volatile bool     seekRequestPending  = false;
static volatile int      seekRequestDelta    = 0;   // akumulowany skok (+/- s)
static volatile bool     seekTargetPending   = false;
static volatile uint32_t seekTargetSec       = 0;   // docelowa sekunda od poczatku utworu
static volatile bool     stopRequestPending  = false;
static volatile bool     volRequestPending   = false;
static volatile uint8_t  volRequestValue     = AUDIO_VOLUME;
static volatile bool     infoSquelch         = false;

static volatile bool s_seekMuted = false;
static volatile bool s_seekCue   = false;   // FF/REW: slyszalne fragmenty, ciszej

// Docelowa sekunda wznowienia, dopoki dekoder do niej nie doskoczy. Do tego czasu
// dekoder gra (wyciszony) od poczatku pliku i jego czas nie moze trafic na ekran
// ani do NVS (nadpisalby zapamietana pozycje).
static volatile uint32_t s_resumeTargetSec = 0;

// =============================================================================
// Wyciszanie sprzętowe DAC (XSMT)
// =============================================================================

void audioSetSeekCue(bool on) {
    s_seekCue = on;
}

void audioSetMute(bool mute) {
    digitalWrite(I2S_XSMT_PIN, mute ? LOW : HIGH);
}

void audioSetSeekMute(bool mute) {
    s_seekMuted = mute;
    audioSetMute(mute);
}

// =============================================================================
// Task dekodowania audio (Core 0, FreeRTOS)
// =============================================================================

static void audioTaskFunc(void* param) {
    (void)param;
    Serial.printf("[Audio] Task dekodowania uruchomiony na rdzeniu %d\n", xPortGetCoreID());
    unsigned long lastDebugTime  = 0;
    unsigned long playStartedMs  = 0;
    bool          dacUnmuted     = false;
    uint32_t      pendingResumeSec = 0;
    unsigned long resumeIssuedMs = 0;
    bool          cueApplied     = false;
    constexpr unsigned long RESUME_GIVE_UP_MS = 5000;

    for (;;) {
        // --- Skanowanie / wczytanie indeksu pendrive'a na Core 0 (z dala od Unilink na Core 1) ---
        if (scanRequestPending) {
            scanRequestPending = false;
            if (usbDriveIsMounted()) {
                MediaIndex::scanDiscs();
            }
        }

        // --- Obsługa żądania nowej piosenki (ma pierwszenstwo przed zaleglym stop/seek) ---
        if (playRequestPending) {
            playRequestPending = false;
            stopRequestPending = false;
            seekRequestPending = false;
            seekRequestDelta   = 0;
            seekTargetPending  = false;
            pendingResumeSec   = playRequestStartSec;
            playRequestStartSec = 0;
            audioSetMute(true);
            dacUnmuted = false;
            playStartedMs = 0;

            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.stopSong();
            bool result = audio.connecttoFS(usbDriveGetFS(), playRequestPath);
            if (audioMutex) xSemaphoreGive(audioMutex);

            Serial.printf("[Audio] Async connecttoFS(\"%s\") = %s\n", playRequestPath, result ? "OK" : "FAIL");

            if (!result) {
                isPlaying = false;
                songStarted = false;
                pendingResumeSec = 0;
                s_resumeTargetSec = 0;
                songFinishedFlag = true; // Pomiń do następnego utworu
                Diagnostics::setError(Diagnostics::SystemError::FileErr);
            } else {
                isPlaying = true;
                if (Diagnostics::getError() == Diagnostics::SystemError::FileErr) {
                    Diagnostics::clearError(Diagnostics::SystemError::FileErr);
                }
                Serial.printf("[Audio] ▶ Odtwarzam: %s (rozpoczęto dekodowanie)\n", playRequestPath);
            }
            trackChanging = false;
        }

        // --- Żądania sterujace z Core 1 (nieblokujace dla glownej petli) ---
        if (stopRequestPending) {
            stopRequestPending = false;
            seekRequestPending = false;
            seekRequestDelta   = 0;
            seekTargetPending  = false;
            audioSetMute(true);
            dacUnmuted = false;
            playStartedMs = 0;
            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.stopSong();
            if (audioMutex) xSemaphoreGive(audioMutex);
            isPlaying = false;
            songStarted = false;
            pendingResumeSec = 0;
            s_resumeTargetSec = 0;
        }

        const bool cue = s_seekCue;
        if (volRequestPending || cue != cueApplied) {
            volRequestPending = false;
            cueApplied = cue;
            const uint8_t v = volRequestValue;
            const uint8_t applied = (cue && v > SEEK_CUE_VOLUME_DROP) ? (uint8_t)(v - SEEK_CUE_VOLUME_DROP)
                                  : (cue ? 1 : v);
            if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
            audio.setVolume(applied);
            if (audioMutex) xSemaphoreGive(audioMutex);
        }

        if (seekTargetPending) {
            seekTargetPending  = false;
            seekRequestPending = false;
            seekRequestDelta   = 0;
            uint32_t target = seekTargetSec;
            if (audio.isRunning()) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                uint32_t dur = audio.getAudioFileDuration();
                if (dur > 1 && target >= dur) target = dur - 1;
                audio.setAudioPlayPosition((uint16_t)target);
                if (audioMutex) xSemaphoreGive(audioMutex);
            }
        } else if (seekRequestPending) {
            seekRequestPending = false;
            int d = seekRequestDelta;
            seekRequestDelta = 0;
            if (d != 0 && audio.isRunning()) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                audio.setTimeOffset(d);
                if (audioMutex) xSemaphoreGive(audioMutex);
            }
        }

        if (audioMutex && xSemaphoreTake(audioMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
            audio.loop();

            if (isPlaying && millis() - lastDebugTime > 1000) {
                if (DEBUG_VERBOSE) {
                    uint32_t size = audio.getFileSize();
                    uint32_t time = audio.getAudioCurrentTime();
                    bool running = audio.isRunning();
                    Serial.printf("[Audio-Diag] FileSize: %lu bytes | Czas: %lu s | isRunning: %d\n",
                                  (unsigned long)size, (unsigned long)time, running);
                }
                lastDebugTime = millis();
            }

            xSemaphoreGive(audioMutex);
        }

        // --- Sterowanie wyciszeniem sprzętowym DAC (XSMT na GPIO 16) ---
        if (isPlaying && audio.isRunning()) {
            songStarted = true;
            if (playStartedMs == 0) {
                playStartedMs = millis();
            }
            if (pendingResumeSec > 0) {
                if (audioMutex) xSemaphoreTake(audioMutex, portMAX_DELAY);
                const uint32_t dur = audio.getAudioFileDuration();
                if (dur > 0) {
                    if (dur > 2 && pendingResumeSec >= dur - 1) {
                        Serial.printf("[Audio] Zapamietana pozycja %lu s poza utworem (%lu s) — gram od poczatku\n",
                                      (unsigned long)pendingResumeSec, (unsigned long)dur);
                        pendingResumeSec  = 0;
                        s_resumeTargetSec = 0;
                    } else if (audio.setAudioPlayPosition((uint16_t)pendingResumeSec)) {
                        Serial.printf("[Audio] Wznowiono pozycję odtwarzania od: %lu s (po %lu ms)\n",
                                      (unsigned long)pendingResumeSec, millis() - playStartedMs);
                        pendingResumeSec = 0;
                        resumeIssuedMs   = millis();
                        playStartedMs    = millis();   // odcisz ~100 ms po skoku
                    }
                } else if (millis() - playStartedMs > RESUME_GIVE_UP_MS) {
                    Serial.printf("[Audio] Nie udalo sie wznowic od %lu s (brak bitrate) — gram od poczatku\n",
                                  (unsigned long)pendingResumeSec);
                    pendingResumeSec  = 0;
                    s_resumeTargetSec = 0;
                }
                if (audioMutex) xSemaphoreGive(audioMutex);
            } else if (s_resumeTargetSec != 0) {
                if (audio.getAudioCurrentTime() + 2 >= s_resumeTargetSec ||
                    millis() - resumeIssuedMs > 2000) {
                    s_resumeTargetSec = 0;
                }
            }
            if (!s_seekMuted && !dacUnmuted && pendingResumeSec == 0 && (millis() - playStartedMs >= 100)) {
                audioSetMute(false);
                dacUnmuted = true;
                Serial.println("[Audio] DAC XSMT (GPIO 16) -> HIGH (Odciszono)");
            } else if (s_seekMuted && dacUnmuted) {
                audioSetMute(true);
                dacUnmuted = false;
            }
        } else {
            if (dacUnmuted) {
                audioSetMute(true);
                dacUnmuted = false;
                Serial.println("[Audio] DAC XSMT (GPIO 16) -> LOW (Wyciszono)");
            }
            playStartedMs = 0;
        }

        vTaskDelay(isPlaying ? 1 : 10);
    }
}

// =============================================================================
// Publiczne API
// =============================================================================

bool audioInit() {
    Serial.println("[Audio] Inicjalizacja...");

    if (!MediaIndex::init()) {
        return false;
    }

    // 0. Konfiguracja pinu wyciszenia sprzętowego DAC (XSMT na GPIO 16) — wycisz na starcie
    pinMode(I2S_XSMT_PIN, OUTPUT);
    audioSetMute(true);

    // 1. Sprawdzenie zwarcia linii I2S do 3.3V (VCC) przed konfiguracją I2S
    pinMode(I2S_BCK_PIN, INPUT_PULLDOWN);
    pinMode(I2S_LRCK_PIN, INPUT_PULLDOWN);
    pinMode(I2S_DIN_PIN, INPUT_PULLDOWN);
    delay(2);
    if (digitalRead(I2S_BCK_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin BCK (GPIO %d) zwarty do 3.3V!\n", I2S_BCK_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_BCK_PIN);
    } else if (digitalRead(I2S_LRCK_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin LRCK (GPIO %d) zwarty do 3.3V!\n", I2S_LRCK_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_LRCK_PIN);
    } else if (digitalRead(I2S_DIN_PIN) == HIGH) {
        Serial.printf("[Audio] BŁĄD: Pin DIN (GPIO %d) zwarty do 3.3V!\n", I2S_DIN_PIN);
        Diagnostics::setError(Diagnostics::SystemError::DacPinShort, I2S_DIN_PIN);
    }

    // 2. Inicjalizacja USB Host (pendrive)
    if (!usbDriveInit()) {
        Serial.println("[Audio] BŁĄD: USB Host nie uruchomiony!");
        Diagnostics::setError(Diagnostics::SystemError::UsbHostErr);
    }

    // 3. Konfiguracja I2S -> PCM5102A
    bool pinoutOk = audio.setPinout(I2S_BCK_PIN, I2S_LRCK_PIN, I2S_DIN_PIN);
    Serial.printf("[Audio] setPinout(BCK=%d, LRCK=%d, DIN=%d) = %s\n",
                  I2S_BCK_PIN, I2S_LRCK_PIN, I2S_DIN_PIN, pinoutOk ? "OK" : "FAIL");
    if (!pinoutOk) {
        Diagnostics::setError(Diagnostics::SystemError::DacInitErr);
    }
    audio.setVolume(AUDIO_VOLUME);

    audioMutex = xSemaphoreCreateMutex();
    if (!audioMutex) {
        Serial.println("[Audio] BŁĄD: Nie mogę utworzyć mutexu audio!");
        Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
        return false;
    }

    // Task dekodowania audio — Core 0 (razem z USB Host), priorytet 2.
    BaseType_t ret = xTaskCreatePinnedToCore(
        audioTaskFunc, "audio_dec", 8192, NULL, 2, &audioTaskHandle, 0);
    if (ret != pdPASS) {
        Serial.println("[Audio] BŁĄD: Nie mogę uruchomić tasku audio!");
        Diagnostics::setError(Diagnostics::SystemError::AudioTaskErr);
        return false;
    }

    if (usbDriveIsMounted()) {
        wasUsbMounted = true;
        scanRequestPending = true;
        Serial.println("[Audio] Inicjalizacja zakończona — skan pendrive'a zlecony na Core 0.");
    } else {
        Serial.println("[Audio] Inicjalizacja I2S zakończona — oczekuję na pendrive.");
    }

    return true;
}

bool audioPlayTrack(uint8_t unit, uint8_t disc, uint8_t track, uint32_t startSec) {
    if (!usbDriveIsMounted()) {
        Serial.println("[Audio] Pendrive nie zamontowany — nie mogę odtwarzać.");
        if (!usbDriveIsConnected()) {
            Diagnostics::setError(Diagnostics::SystemError::NoUsb);
        } else {
            Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
        }
        return false;
    }

    if (unit >= NUM_CHANGERS || disc < 1 || disc > MAX_DISCS || track < 1 || track > MAX_TRACKS) {
        Serial.printf("[Audio] Nieprawidłowy unit=%u disc=%u track=%u\n",
                      (unsigned)unit, (unsigned)disc, (unsigned)track);
        return false;
    }

    if (!MediaIndex::isReady()) return false;

    if (MediaIndex::trackCount(unit, disc) == 0) {
        Serial.printf("[Audio] Pusty dysk ZM%uCD%02d\n", (unsigned)(unit + 1), disc);
        Diagnostics::setError(Diagnostics::SystemError::EmptyDisc);
        audioStop();
        return false;
    }

    char path[192];
    if (!MediaIndex::findTrackPath(unit, disc, track, path, sizeof(path))) {
        Serial.printf("[Audio] Brak pliku: ZM%uCD%02d track %d (maks=%d)\n",
                      (unsigned)(unit + 1), disc, track, MediaIndex::trackCount(unit, disc));
        Diagnostics::setError(Diagnostics::SystemError::FileErr);
        audioStop();
        return false;
    }

    if (Diagnostics::getError() == Diagnostics::SystemError::EmptyDisc ||
        Diagnostics::getError() == Diagnostics::SystemError::FileErr) {
        Diagnostics::clearError(Diagnostics::getError());
    }

    audioSetMute(true);
    isPlaying           = false;
    activeAudioUnit     = (int8_t)unit;
    strlcpy(playRequestPath, path, sizeof(playRequestPath));
    playRequestStartSec = startSec;
    s_resumeTargetSec   = startSec;
    songFinishedFlag    = false;
    stopRequestPending  = false;
    seekRequestPending  = false;
    seekRequestDelta    = 0;
    seekTargetPending   = false;
    trackChanging       = true;
    songStarted         = false;
    playRequestPending  = true;

    return true;
}

void audioStop() {
    audioSetMute(true);
    isPlaying          = false;
    activeAudioUnit    = -1;
    playRequestPending = false;
    trackChanging      = false;
    songFinishedFlag   = false;
    stopRequestPending = true;
    Serial.println("[Audio] ⏹ Zatrzymano (zlecone).");
}

void audioStopUnit(uint8_t unit) {
    if (activeAudioUnit == (int8_t)unit) {
        audioStop();
    }
}

bool audioIsPlaying() {
    return isPlaying && audio.isRunning();
}

bool audioIsPlayingUnit(uint8_t unit) {
    return (activeAudioUnit == (int8_t)unit) && audioIsPlaying();
}

bool audioIsBusyChangingTrack() {
    return playRequestPending || trackChanging;
}

bool audioIsBusyChangingTrackUnit(uint8_t unit) {
    return (activeAudioUnit == (int8_t)unit) && audioIsBusyChangingTrack();
}

int8_t audioActiveUnit() {
    return activeAudioUnit;
}

uint32_t audioGetCurrentTimeSec() {
    if (!audioIsPlaying()) return 0;
    const uint32_t target = s_resumeTargetSec;
    if (target != 0) return target;
    return audio.getAudioCurrentTime();
}

uint32_t audioGetDurationSec() {
    return audio.getAudioFileDuration();
}

bool audioSeekRelative(int deltaSec) {
    if (!audioIsPlaying()) return false;
    seekRequestDelta += deltaSec;
    seekRequestPending = true;
    return true;
}

bool audioSeekToSec(uint32_t targetSec) {
    if (!audioIsPlaying()) return false;
    seekTargetSec = targetSec;
    seekTargetPending = true;
    return true;
}

void audioSetInfoSquelch(bool squelch) {
    infoSquelch = squelch;
}

bool audioSongFinished(uint8_t unit) {
    if (songFinishedFlag && activeAudioUnit == (int8_t)unit) {
        songFinishedFlag = false;
        return true;
    }
    return false;
}

void audioLoop() {
    // --- Hot-plug/unplug pendrive'a ---
    bool isMounted = usbDriveIsMounted();

    if (isMounted && !wasUsbMounted) {
        Serial.println("[Audio] Pendrive podpięty — zlecam skanowanie na Core 0...");
        MediaIndex::invalidate(/*clearPendingSave=*/false);
        if (Diagnostics::getError() == Diagnostics::SystemError::NoUsb ||
            Diagnostics::getError() == Diagnostics::SystemError::UsbFsErr) {
            Diagnostics::clearError(Diagnostics::getError());
        }
        scanRequestPending = true;
    } else if (!isMounted && wasUsbMounted) {
        Serial.println("[Audio] Pendrive odłączony — zatrzymuję odtwarzanie.");
        audioSetMute(true);
        stopRequestPending = true;
        scanRequestPending = false;
        isPlaying          = false;
        songFinishedFlag   = false;
        MediaIndex::invalidate(/*clearPendingSave=*/true);
        if (!usbDriveIsConnected()) {
            Diagnostics::setError(Diagnostics::SystemError::NoUsb);
        } else {
            Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
        }
    }
    wasUsbMounted = isMounted;

    // Okresowe sprawdzanie stanu USB/plików (jeśli brak błędów sprzętowych DAC)
    Diagnostics::SystemError currErr = Diagnostics::getError();
    if (currErr != Diagnostics::SystemError::DacPinShort &&
        currErr != Diagnostics::SystemError::DacInitErr &&
        currErr != Diagnostics::SystemError::AudioTaskErr) {
        if (!usbDriveHostIsRunning()) {
            Diagnostics::setError(Diagnostics::SystemError::UsbHostErr);
        } else if (!isMounted) {
            if (millis() >= USB_ERROR_GRACE_MS) {
                if (usbDriveIsConnected()) {
                    Diagnostics::setError(Diagnostics::SystemError::UsbFsErr);
                } else {
                    Diagnostics::setError(Diagnostics::SystemError::NoUsb);
                }
            }
        } else if (MediaIndex::isReady() && MediaIndex::totalTrackCount() == 0) {
            Diagnostics::setError(Diagnostics::SystemError::NoTracks);
        }
    }

    // --- Wykryj koniec piosenki (zabezpieczenie) ---
    static unsigned long notRunningSince = 0;
    if (isPlaying && !trackChanging && !playRequestPending) {
        if (audio.isRunning()) {
            songStarted = true;
            notRunningSince = 0;
        } else {
            if (notRunningSince == 0) {
                notRunningSince = millis();
            } else if (millis() - notRunningSince > (songStarted ? 300UL : 800UL)) {
                Serial.println("[Audio] Wykryto koniec odtwarzania (isRunning()==false, debounce)");
                audioSetMute(true);
                isPlaying        = false;
                songStarted      = false;
                songFinishedFlag = true;
                notRunningSince  = 0;
            }
        }
    } else {
        notRunningSince = 0;
    }
}

void audioRescan() {
    if (usbDriveIsMounted()) {
        Serial.println("[Audio] Ponowne skanowanie pendrive'a (zlecone na Core 0)...");
        scanRequestPending = true;
    }
}

void audioSetVolume(uint8_t vol) {
    if (vol > 21) vol = 21;
    volRequestValue = vol;
    volRequestPending = true;
    Serial.printf("[Audio] Głośność: %d/21 (zlecone)\n", vol);
}

// --- Cienkie przekierowania do MediaIndex ---
uint8_t  audioGetTrackCount(uint8_t unit, uint8_t disc)                                     { return MediaIndex::trackCount(unit, disc); }
uint16_t audioGetUnitTrackCount(uint8_t unit)                                               { return MediaIndex::unitTrackCount(unit); }
uint16_t audioGetTotalTrackCount()                                                          { return MediaIndex::totalTrackCount(); }
bool     audioIndexReady()                                                                  { return MediaIndex::isReady(); }
size_t   audioGetTrackName(uint8_t unit, uint8_t disc, uint8_t track, char* out, size_t n)  { return MediaIndex::trackName(unit, disc, track, out, n); }
size_t   audioGetDiscName(uint8_t unit, uint8_t disc, char* out, size_t n)                  { return MediaIndex::discName(unit, disc, out, n); }
uint8_t  audioFindNextNonEmptyDisc(uint8_t unit, uint8_t disc)                              { return MediaIndex::findNextNonEmptyDisc(unit, disc); }
uint8_t  audioFindPrevNonEmptyDisc(uint8_t unit, uint8_t disc)                              { return MediaIndex::findPrevNonEmptyDisc(unit, disc); }
void     audioRefreshIndexFreeClusters()                                                    { MediaIndex::markFreeClustersDirty(); }
void     audioSaveIndexIfPending()                                                          { MediaIndex::saveIfPending(); }

// =============================================================================
// Callbacki biblioteki ESP32-audioI2S
// =============================================================================

void audio_info(const char* info) {
    if (!info || infoSquelch) return;
    if (strstr(info, "decode error") ||
        strstr(info, "INVALID_") ||
        strstr(info, "syncword") ||
        strstr(info, "stream ready") ||
        strstr(info, "buffers freed") ||
        strstr(info, "Reading file") ||
        strstr(info, "Content-Length") ||
        strstr(info, "ID3 ") ||
        strstr(info, "Audio-Length") ||
        strstr(info, "Channels:") ||
        strstr(info, "SampleRate") ||
        strstr(info, "BitsPerSample") ||
        strstr(info, "BitRate") ||
        strstr(info, "PSRAM") ||
        strstr(info, "MP3Decoder") ||
        strstr(info, "inputBufferSize") ||
        strstr(info, "free Heap")) {
        return;
    }
    Serial.printf("[Audio-info] %s\n", info);
}

void audio_id3data(const char* info) { (void)info; }

void audio_eof_mp3(const char* info) {
    Serial.printf("[Audio-eof] Koniec utworu: %s\n", info);
    songFinishedFlag = true;
    isPlaying        = false;
    songStarted      = false;
}

void audio_showstation(const char* info)     { Serial.printf("[Audio-station] %s\n", info); }
void audio_showstreamtitle(const char* info) { Serial.printf("[Audio-title] %s\n", info); }
void audio_bitrate(const char* info)         { Serial.printf("[Audio-bitrate] %s\n", info); }
void audio_commercial(const char* info)      { Serial.printf("[Audio-commercial] %s\n", info); }
void audio_icyurl(const char* info)          { Serial.printf("[Audio-icyurl] %s\n", info); }
void audio_lasthost(const char* info)        { Serial.printf("[Audio-lasthost] %s\n", info); }
void audio_eof_speech(const char* info)      { Serial.printf("[Audio-eof-speech] %s\n", info); }
