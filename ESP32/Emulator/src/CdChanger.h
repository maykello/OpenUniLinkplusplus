#ifndef CD_CHANGER_H
#define CD_CHANGER_H

#include <Arduino.h>
#include "UnilinkFrame.h"

// =============================================================================
// CdChanger - model wirtualnych zmieniarek CD (NUM_CHANGERS x 14 plyt)
// =============================================================================
// Trzyma niezalezny stan odtwarzania (plyta / utwor / czas), maszyne stanow
// mechanizmu i pamiec nieulotna ostatniego utworu (NVS) dla kazdej emulowanej
// zmieniarki (`unit` = 0 .. NUM_CHANGERS - 1) oraz koordynuje wspoldzielony
// dekoder AudioPlayer. Nie wie nic o magistrali UniLink ani o ramkach.
// =============================================================================

namespace CdChanger {

using MechState = UnilinkFrame::MechState;

enum class RepeatMode : uint8_t { Off, One, All };
struct PlayModes {
    RepeatMode repeat;
    bool shuffle;
    bool intro;
};

void enqueueModeIcons(uint8_t unit);
void begin();

// WATKI: cala logika zmieniarek dziala w zadaniu protokolu Unilink;
// petla glowna wola wylacznie servicePersist/persistNow.
void update(uint8_t unit, unsigned long now, bool radioEngaged, bool selected);
void servicePersist(bool flashWriteAllowed);
void persistNow();

void serviceAutoAdvance(uint8_t unit);
void serviceMediaMount(uint8_t unit, bool allocated, bool selected);
void serviceSeekRepeat(uint8_t unit, unsigned long now);
void stopSeekScan(uint8_t unit);

void handlePlayCommand(uint8_t unit);
void nextTrack(uint8_t unit);
void prevTrack(uint8_t unit);
void nextDisc(uint8_t unit);
void prevDisc(uint8_t unit);
void seek(uint8_t unit, int deltaSec);
void selectDiscTrack(uint8_t unit, uint8_t disc, uint8_t track);

void toggleRepeat(uint8_t unit);
void toggleShuffle(uint8_t unit);
void toggleIntro(uint8_t unit);

void resetToInit(uint8_t unit);
void resetToAllocated(uint8_t unit);
void noteFirstPing(uint8_t unit);
// Radio odpytalo nas o status (01 12) lub pobralo ekran (01 13) — stany
// przejsciowe koncza sie dopiero, gdy radio zdazylo je zobaczyc.
void notePolled(uint8_t unit);
void sleep(uint8_t unit);
void wake(uint8_t unit);

MechState  mechState(uint8_t unit);
bool       isSeeking(uint8_t unit);
uint8_t    statusByte(uint8_t unit);
uint8_t    disk(uint8_t unit);
uint8_t    track(uint8_t unit);
uint8_t    minutes(uint8_t unit);
uint8_t    seconds(uint8_t unit);

PlayModes  playModes(uint8_t unit);
RepeatMode repeatMode(uint8_t unit);
bool       shuffle(uint8_t unit);
bool       intro(uint8_t unit);

void setDisk(uint8_t unit, uint8_t disc);
void setTrack(uint8_t unit, uint8_t track);

bool isDisplayDirty(uint8_t unit);
void clearDisplayDirty(uint8_t unit);

struct NextTrackResult {
    uint8_t nextDisc;
    uint8_t nextTrack;
};

NextTrackResult modelNextTrack(uint8_t unit, PlayModes modes, uint8_t disc, uint8_t track,
                               uint8_t maxDisc, uint8_t maxTrack);

} // namespace CdChanger

#endif // CD_CHANGER_H