#include "UnilinkFrame.h"

// =============================================================================
// UnilinkFrame — implementacja czystej logiki ramek UniLink.
// Brak zaleznosci sprzetowych: tylko arytmetyka na bajtach.
// =============================================================================

namespace UnilinkFrame {

uint8_t statusByte(MechState s) {
    switch (s) {
        case MechState::Playing:      return 0x00;
        case MechState::ChangedCd:    return 0x20;
        // CDX-M670 na kod 0x21 (Seeking) gasi licznik czasu ("--:--"), wiec
        // podczas FF/REW raportujemy 0x00 (Playing) i przesuwamy sam czas.
        case MechState::Seeking:      return 0x00;
        case MechState::Changing:     return 0x40;
        case MechState::LoadingTrack: return 0x40;
        case MechState::Idle:         return 0x80;
        case MechState::Ejecting:     return 0xC0;
        case MechState::Init:         return 0x80;
    }
    return 0x80;
}

FrameSize sizeFromCmd1(uint8_t cmd1) {
    if (cmd1 < 0x80) {
        return FrameSize::Short;
    }
    if (cmd1 < 0xC0) {
        return FrameSize::Middle;
    }
    return FrameSize::Long;
}

int lengthFromCmd1(uint8_t cmd1) {
    return static_cast<int>(sizeFromCmd1(cmd1));
}

uint8_t parity1(uint8_t rad, uint8_t tad, uint8_t cmd1, uint8_t cmd2) {
    return static_cast<uint8_t>(rad + tad + cmd1 + cmd2);
}

uint8_t parity2(uint8_t parity1, const uint8_t* data, int dataLen) {
    uint8_t sum = parity1;
    if (data != nullptr) {
        for (int i = 0; i < dataLen; ++i) {
            sum = static_cast<uint8_t>(sum + data[i]);
        }
    }
    return sum;
}

ValidateResult validate(const uint8_t* frame, int len) {
    if (frame == nullptr) {
        return ValidateResult::BadLength;
    }
    if (len != 6 && len != 11 && len != 16) {
        return ValidateResult::BadLength;
    }

    const uint8_t p1 = parity1(frame[0], frame[1], frame[2], frame[3]);
    if (frame[4] != p1) {
        return ValidateResult::BadParity1;
    }

    if (len == 6) {
        if (frame[5] != 0x00) {
            return ValidateResult::BadEnd;
        }
        return ValidateResult::Ok;
    }

    const int dataLen = len - 7;
    const uint8_t p2 = parity2(p1, &frame[5], dataLen);
    if (frame[len - 2] != p2) {
        return ValidateResult::BadParity2;
    }
    if (frame[len - 1] != 0x00) {
        return ValidateResult::BadEnd;
    }
    return ValidateResult::Ok;
}

uint8_t encodeDiscNibble(uint8_t discNumber) {
    return static_cast<uint8_t>(0xF0 | (discNumber & 0x0F));
}

uint8_t discNibbleToNumber(uint8_t encoded) {
    return static_cast<uint8_t>(encoded & 0x0F);
}

uint8_t discHighNibble(uint8_t discNumber, uint8_t flags) {
    return static_cast<uint8_t>(((discNumber & 0x0F) << 4) | (flags & 0x0F));
}

uint8_t encodeBcd(uint8_t value) {
    return static_cast<uint8_t>(((value / 10) << 4) | (value % 10));
}

uint8_t decodeBcd(uint8_t bcd) {
    return static_cast<uint8_t>(((bcd >> 4) & 0x0F) * 10 + (bcd & 0x0F));
}

uint8_t encodeBcdFpad(uint8_t value) {
    if (value < 10) {
        return static_cast<uint8_t>(0xF0 | value);
    }
    return encodeBcd(value);
}

void encodeIconData(uint8_t repeatMode, bool shuffle, bool intro, uint8_t* out) {
    if (out == nullptr) {
        return;
    }
    uint8_t repeatBits;
    switch (repeatMode) {
        case 1:  repeatBits = 0x09; break;
        case 2:  repeatBits = 0x0A; break;
        default: repeatBits = 0x08; break;
    }
    const uint8_t introBits = intro ? 0x30 : 0x20;

    out[0] = static_cast<uint8_t>(introBits | repeatBits);
    out[1] = shuffle ? 0xD0 : 0x80;
    out[2] = 0x80;
    out[3] = 0x00;
}

void decodeIconData(const uint8_t* data, uint8_t& repeatMode, bool& shuffle, bool& intro) {
    if (data == nullptr) {
        repeatMode = 0;
        shuffle = false;
        intro = false;
        return;
    }
    switch (data[0] & 0x0F) {
        case 0x09: repeatMode = 1; break;
        case 0x0A: repeatMode = 2; break;
        default:   repeatMode = 0; break;
    }
    intro   = ((data[0] & 0xF0) == 0x30);
    shuffle = (data[1] == 0xD0);
}

} // namespace UnilinkFrame
