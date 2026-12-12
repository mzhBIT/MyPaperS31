#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <esp_err.h>

namespace s31_recorder {
constexpr char directory[] = "/sdcard/recordings";
struct Wav {
    uint32_t rate = 0;
    uint32_t bytes = 0;
    uint32_t duration() const { return rate ? uint64_t(bytes) * 500 / rate : 0; }
    // Fixed PCM layout written by both S31 recording modes.
    bool read(FILE *file) {
        uint8_t h[44];
        if (fread(h, 1, sizeof(h), file) != sizeof(h) ||
            memcmp(h,"RIFF",4) || memcmp(h+8,"WAVEfmt ",8) || memcmp(h+36,"data",4) ||
            memcmp(h+16,"\x10\0\0\0\x01\0\x01\0",8) ||
            h[32] != 2 || h[33] || h[34] != 16 || h[35]) return false;
        memcpy(&rate,h+24,4);
        memcpy(&bytes,h+40,4);
        if (rate < 8000 || rate > 96000 || !bytes || (bytes & 1)) return false;
        if (fseek(file,0,SEEK_END) || ftell(file) < int64_t(44) + bytes) return false;
        return fseek(file,44,SEEK_SET) == 0;
    }
};
esp_err_t start();
void pause(bool paused);
void stop();
uint32_t elapsed();
unsigned peak();
esp_err_t play(const char *path, uint32_t position_ms);
bool is_playing();
bool seek(uint32_t position_ms);
}
