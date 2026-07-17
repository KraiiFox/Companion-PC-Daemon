#ifndef UNIFIED_PACKET_H
#define UNIFIED_PACKET_H

#include <cstdint>

#pragma pack(push, 1)
struct UnifiedPacket {
    uint32_t magic;
    float cpuTemp;
    float ramPercent;
    float vramPercent;
    char mediaTitle[40];
    char mediaArtist[20];
    uint16_t mediaPos;
    uint16_t mediaDur;
    bool isPlaying;
    char notifApp[16];
    char notifText[48];
    char notifBody[256];        // Expanded for Assistant responses/longer notifications
    char timeStr[10];
    char dateStr[22];
    uint8_t artBytes[288];      // 48x48 1-bit dithered album art
    uint8_t notifIconBytes[32]; // 16x16 1-bit notification icon (inverted: dark=1)
    bool artChanged;            // Signals ESP32 to trigger art wipe animation
    int8_t weatherTemp;         // Current temperature in Celsius
    uint8_t weatherCode;        // 0=clear,1=pcloud,2=cloud,3=rain,4=snow,5=storm
    uint8_t volume;             // System volume 0-100
    uint8_t cpuUsage;           // CPU usage percent 0-100
};
#pragma pack(pop)

#endif // UNIFIED_PACKET_H
