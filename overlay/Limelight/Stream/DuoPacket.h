// Shared by the iOS connection and native negotiation test. Include Limelight.h first.
#pragma once
#include <stdbool.h>

// Select before LiStartConnection(), not after SDP and never by dropping packets.
// 448 accounts for the optional 32 byte encrypted prefix. 16-byte aligned.
static inline bool duoChoosePacket(PSTREAM_CONFIGURATION cfg, bool enabled, bool sunshine) {
    if (!enabled || !sunshine || cfg->bitrate < 1000 || cfg->bitrate > 2500 ||
        cfg->width > 1920 || cfg->height > 1080 || cfg->width < 640 || cfg->height < 360 ||
        (cfg->fps != 60 && cfg->fps != 90) || cfg->packetSize < 448) {
        return false;
    }
    // AUTO replaces the packet size after address resolution for a public IP.
    cfg->streamingRemotely = STREAM_CFG_REMOTE;
    cfg->packetSize = 448;
    return true;
}
