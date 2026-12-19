#pragma once

#include "session.hpp"

namespace gnx {

// Requested stream shape. Full keeps the tier. Balanced asks for 75% of the
// tier bitrate at 60 fps. Battery asks for 50% and 30 fps. H.264 only.
struct StreamProfile {
    int width = 1920;
    int height = 1080;
    int bitrate_kbps = 20000;
    int fps = 60;
};

inline StreamProfile stream_profile(QualityTier tier, int budget) {
    StreamProfile profile;
    switch (tier) {
        case QualityTier::P720:
            profile = {1280, 720, 10000, 60};
            break;
        case QualityTier::P1080:
            profile = {1920, 1080, 20000, 60};
            break;
        case QualityTier::P1080HQ:
            profile = {1920, 1080, 30000, 60};
            break;
    }
    if (budget == 1) {
        profile.bitrate_kbps = profile.bitrate_kbps * 3 / 4;
    } else if (budget == 2) {
        profile.bitrate_kbps = profile.bitrate_kbps / 2;
        profile.fps = 30;
    }
    return profile;
}

}  // namespace gnx
