// Host test: decoder init, flush, and re-init. No Switch hardware.
#include <cstdio>

#include "../src/switch/stream/video_decoder.hpp"

int main() {
    gnx::stream::VideoDecoder decoder;
    if (!decoder.init(nullptr)) {
        std::fprintf(stderr, "decoder init failed\n");
        return 1;
    }
    const uint8_t garbage[] = {0x00, 0x00, 0x00, 0x01, 0x00, 0x11, 0x22};
    decoder.decode(garbage, sizeof(garbage));
    decoder.flush();
    if (decoder.take_error()) {
        // A corrupt unit may set the error flag; flush must clear it so the
        // next generation does not inherit the previous failure.
        std::fprintf(stderr, "flush left a decoder error latched\n");
        decoder.shutdown();
        return 1;
    }
    decoder.shutdown();
    if (!decoder.init(nullptr)) {
        std::fprintf(stderr, "decoder re-init failed\n");
        return 1;
    }
    decoder.flush();
    decoder.shutdown();
    std::printf("decoder reinit passed\n");
    return 0;
}
