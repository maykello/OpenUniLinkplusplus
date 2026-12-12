#ifndef CD_CHANGER_H
#define CD_CHANGER_H

#include <Arduino.h>
#include "UnilinkFrame.h"

// =============================================================================
// CdChanger - model wirtualnej 10-plytowej zmieniarki CD
// =============================================================================
// Trzyma stan odtwarzania (plyta / utwor / czas), maszyne stanow mechanizmu,
// pamiec nieulotna ostatniego utworu (NVS) oraz koordynuje rzeczywiste
// odtwarzanie plikow przez modul AudioPlayer. Nie wie nic o magistrali UniLink
// ani o ramkach - udostepnia czysty interfejs "co i jak gra".
// =============================================================================

namespace CdChanger {

using MechState = UnilinkFrame::MechState;

enum class RepeatMode : uint8_t { Off, One, All };
struct PlayModes {
    RepeatMode repeat;
    bool shuffle;
    bool intro;
};

void enqueueModeIcons();
void begin();

// WATKI: cala logika zmieniarki dziala w zadaniu protokolu Unilink;
// petla glowna wola wylacznie servicePersist/persistNow.
void update(unsigned long now, bool radioEngaged, bool selected);
void servicePersist(bool flashWriteAllowed);
void persistNow();

void serviceAutoAdvance();
void serviceMediaMount();
void serviceSeekRepeat(unsigned long now);
void stopSeekScan();

void handlePlayCommand();
void nextTrack();
void prevTrack();
void nextDisc();
void prevDisc();
void seek(int deltaSec);
void selectDiscTrack(uint8_t disc, uint8_t track);

void toggleRepeat();
void toggleShuffle();
void toggleIntro();

bool selectNextTrackAuto();

void resetToInit();
void resetToAllocated();
void noteFirstPing();
// Radio odpytalo nas o status (01 12) lub pobralo ekran (01 13) — stany
// przejsciowe koncza sie dopiero, gdy radio zdazylo je zobaczyc.
void notePolled();
void sleep();
void wake();

MechState  mechState();
bool       isSeeking();
uint8_t    statusByte();
uint8_t    disk();
uint8_t    track();
uint8_t    minutes();
uint8_t    seconds();

PlayModes  playModes();
RepeatMode repeatMode();
bool       shuffle();
bool       intro();

void setDisk(uint8_t disc);
void setTrack(uint8_t track);

bool isDisplayDirty();
void clearDisplayDirty();

struct NextTrackResult {
    uint8_t nextDisc;
    uint8_t nextTrack;
};

NextTrackResult modelNextTrack(PlayModes modes, uint8_t disc, uint8_t track,
                               uint8_t maxDisc, uint8_t maxTrack);

} // namespace CdChanger

#endif // CD_CHANGER_H