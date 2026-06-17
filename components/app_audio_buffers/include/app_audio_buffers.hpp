#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace app_audio_buffers {

using sample_t = int16_t;
static constexpr uint32_t DEFAULT_SAMPLE_RATE = 8000;
static constexpr size_t DEFAULT_CAPACITY_FRAMES = 2048;
static constexpr size_t MAX_BUSES = 16;
static constexpr size_t MAX_TAPS_PER_BUS = 8;

struct Format {
    uint32_t sample_rate;
    uint8_t channels;
};

struct BusStats {
    uint32_t frames_written;
    uint32_t overruns;
};

struct TapStats {
    uint32_t frames_read;
    uint32_t frames_dropped;
};

using BusHandle = int;
using TapHandle = int;

esp_err_t create_bus(const char *name, Format format, size_t capacity_frames, BusHandle *out);
BusHandle find_bus(const char *name);
esp_err_t write(BusHandle bus, const sample_t *samples, size_t frames);
esp_err_t create_tap(BusHandle bus, const char *name, TapHandle *out);
esp_err_t read(TapHandle tap, sample_t *samples, size_t max_frames, size_t *frames_read);
esp_err_t get_bus_stats(BusHandle bus, BusStats *out);
esp_err_t get_tap_stats(TapHandle tap, TapStats *out);
esp_err_t get_format(BusHandle bus, Format *out);
size_t list_buses(const char **names, size_t max_count);

} // namespace app_audio_buffers
