#ifndef AUDIO_PLAYER_H
#define AUDIO_PLAYER_H

#include <Arduino.h>

// --- KONFIGURACJA PINÓW I2S (PCM5102A DAC) ---
// SCK -> GND (PCM5102A generuje wewnętrzny zegar z BCK/LRCK)
#define I2S_BCK_PIN    7
#define I2S_LRCK_PIN  15
#define I2S_DIN_PIN   13
#define I2S_XSMT_PIN  16   // Soft Mute PCM5102A (LOW = mute, HIGH = aktywny)

#define MAX_DISCS       14
#define MAX_TRACKS      99
#define AUDIO_VOLUME    18   // 0..21 (ESP32-audioI2S)

bool     audioInit();
bool     audioPlayTrack(uint8_t unit, uint8_t disc, uint8_t track, uint32_t startSec = 0);
void     audioStop();
void     audioStopUnit(uint8_t unit);
bool     audioIsPlaying();
bool     audioIsPlayingUnit(uint8_t unit);
bool     audioIsBusyChangingTrack();
bool     audioIsBusyChangingTrackUnit(uint8_t unit);
int8_t   audioActiveUnit();
uint32_t audioGetCurrentTimeSec();
uint32_t audioGetDurationSec();
bool     audioSeekRelative(int deltaSec);
bool     audioSeekToSec(uint32_t targetSec);

// Wycisza spam logów dekodera podczas skanowania FF/REW.
void     audioSetInfoSquelch(bool squelch);

uint8_t  audioGetTrackCount(uint8_t unit, uint8_t disc);
uint16_t audioGetUnitTrackCount(uint8_t unit);
uint16_t audioGetTotalTrackCount();
bool     audioIndexReady();
size_t   audioGetTrackName(uint8_t unit, uint8_t disc, uint8_t track, char* out, size_t maxLen);
size_t   audioGetDiscName(uint8_t unit, uint8_t disc, char* out, size_t maxLen);
uint8_t  audioFindNextNonEmptyDisc(uint8_t unit, uint8_t disc);
uint8_t  audioFindPrevNonEmptyDisc(uint8_t unit, uint8_t disc);
bool     audioSongFinished(uint8_t unit);

void     audioLoop();
void     audioRescan();
void     audioSaveIndexIfPending();
void     audioRefreshIndexFreeClusters();

void     audioSetVolume(uint8_t vol);
void     audioSetMute(bool mute);
void     audioSetSeekMute(bool mute);
void     audioSetSeekCue(bool on);

#endif // AUDIO_PLAYER_H
