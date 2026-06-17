#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace app_audio_io {

static constexpr size_t MAX_MCP4922_DEVICES = 4;
static constexpr size_t MAX_MCP3202_DEVICES = 4;
static constexpr size_t MAX_MCP4922_PINS = 12;
static constexpr size_t MAX_MCP3202_PINS = 8;

struct SpiPins {
    int sclk;
    int mosi;
    int miso;
};

struct Mcp4922Wiring {
    int cs_gpio;
    int sck_gpio;
    int sdi_gpio;
    int ldac_gpio;
    int shdn_gpio;
    int vrefa_gpio;
    int vrefb_gpio;
    int vouta_gpio;
    int voutb_gpio;
    bool ldac_mcu_controlled;
    bool shdn_mcu_controlled;
};

enum class AdcDriver : uint8_t {
    MCP3202 = 0,
    MCP3002 = 1,
};

enum class VerificationLevel : uint8_t {
    DriverOnly = 0,
    SpiRead = 1,
};

struct Mcp3202Wiring {
    int cs_gpio;
    int clk_gpio;
    int di_gpio;
    int do_gpio;
    int ch0_gpio;
    int ch1_gpio;
    int vref_gpio;
};

struct McpConfig {
    SpiPins dac_spi;
    SpiPins adc_spi;
    int dac_cs[MAX_MCP4922_DEVICES];
    size_t dac_count;
    int adc_cs[MAX_MCP3202_DEVICES];
    size_t adc_count;
    uint32_t sample_rate;
    size_t buffer_frames;
    Mcp4922Wiring dac_wiring[MAX_MCP4922_DEVICES];
    Mcp3202Wiring adc_wiring[MAX_MCP3202_DEVICES];
    AdcDriver adc_driver[MAX_MCP3202_DEVICES];
    bool adc_protocol_feedback_required[MAX_MCP3202_DEVICES];
    VerificationLevel adc_verification_level[MAX_MCP3202_DEVICES];
};

struct IoStatus {
    bool configured;
    bool running;
    bool custom_persisted_loaded;
    size_t dac_count;
    size_t adc_count;
    uint32_t sample_rate;
};

struct WaveInfo {
    bool valid;
    uint32_t sample_rate;
    uint32_t data_bytes;
    uint16_t channels;
    uint16_t bits_per_sample;
};

struct AdcDebugInfo {
    esp_err_t last_error;
    size_t last_error_index;
    uint8_t last_error_channel;
    uint16_t last_error_value;
    uint16_t last_ok_value;
    uint16_t min_value;
    uint16_t max_value;
};

struct PinAssignment {
    char label[32];
    int gpio;
    bool optional;
    bool mcu_controlled;
};

struct DeviceWiringSummary {
    char driver[16];
    char mode[16];
    size_t pin_count;
    PinAssignment pins[MAX_MCP4922_PINS > MAX_MCP3202_PINS ? MAX_MCP4922_PINS : MAX_MCP3202_PINS];
};

bool is_valid_external_gpio(int gpio);
bool is_service_gpio(int gpio);
McpConfig default_config();
McpConfig current_config();
esp_err_t configure_mcp(const McpConfig &cfg);
esp_err_t start();
esp_err_t stop();
IoStatus status();
void register_ports_for_config();
esp_err_t dac_write(size_t dac_index, uint8_t channel, uint16_t value12);
esp_err_t adc_read(size_t adc_index, uint8_t channel, uint16_t *value12);

struct IoReadResult {
    esp_err_t err;
    uint16_t value;
};

IoReadResult adc_read_debug(size_t adc_index, uint8_t channel);
AdcDebugInfo adc_debug_info();
esp_err_t generate_tone(size_t dac_index, uint8_t channel, uint32_t freq_hz, uint32_t duration_ms, uint16_t amplitude = 1200); // direct DAC bypass
esp_err_t generate_dtmf(size_t dac_index, char digit, uint32_t duration_ms, uint16_t amplitude = 900); // direct DAC bypass
esp_err_t generate_tone_source(uint32_t freq_hz, uint32_t duration_ms, uint16_t amplitude = 1200);
esp_err_t generate_dtmf_source(char digit, uint32_t duration_ms, uint16_t amplitude = 900);
esp_err_t dial_dtmf(size_t dac_index, const char *digits, uint32_t offhook_wait_ms, uint32_t tone_ms, uint32_t pause_ms, bool direct = false);
esp_err_t record_wav(const char *path, size_t adc_index, uint8_t channel, uint32_t duration_ms); // direct ADC bypass
esp_err_t record_wav_bus(const char *path, const char *source_bus, uint32_t duration_ms);
esp_err_t adc_start();
esp_err_t adc_stop();
esp_err_t dac_start();
esp_err_t dac_stop();
esp_err_t attach_route(const char *source, const char *sink);
esp_err_t detach_route(const char *source, const char *sink);

static constexpr int CH1817_RI_GPIO = 17;
static constexpr int CH1817_OFFHK_GPIO = 16;

struct Ch1817Config {
    bool auto_pickup;
    uint32_t pickup_delay_ms;
    char command[128];
};

struct DtmfConfig {
    uint32_t tone_ms;
    uint32_t pause_ms;
    uint16_t amplitude;
};

struct ToneConfig {
    uint32_t frequency_hz;
    uint32_t duration_ms;
    uint16_t amplitude;
};

struct RecorderConfig {
    uint32_t duration_ms;
    char default_path[64];
};

using RingCommandCallback = esp_err_t (*)(const char *command);

esp_err_t ch1817_init();
esp_err_t ch1817_start();
esp_err_t ch1817_stop();
esp_err_t ch1817_set_offhook(bool offhook);
int ch1817_offhook_level();
bool ch1817_ring_active();
esp_err_t ch1817_answer_safe(bool force = false);
esp_err_t ch1817_configure(const Ch1817Config &cfg);
Ch1817Config ch1817_config();
esp_err_t ch1817_set_ring_command_callback(RingCommandCallback cb);
esp_err_t config_init();
esp_err_t save_configs();
esp_err_t configure_dtmf(const DtmfConfig &cfg);
esp_err_t configure_tone(const ToneConfig &cfg);
esp_err_t configure_recorder(const RecorderConfig &cfg);
DtmfConfig dtmf_config();
ToneConfig tone_config();
RecorderConfig recorder_config();
esp_err_t mcp_config_text(char *buf, size_t len);
esp_err_t audio_io_validate_text(char *buf, size_t len);
esp_err_t mcp3202_device_text(size_t index, char *buf, size_t len);
esp_err_t mcp3202_validate_text(size_t index, char *buf, size_t len);
esp_err_t mcp3002_device_text(size_t index, char *buf, size_t len);
esp_err_t mcp3002_validate_text(size_t index, char *buf, size_t len);
esp_err_t mcp4922_device_text(size_t index, char *buf, size_t len);
esp_err_t mcp4922_validate_text(size_t index, char *buf, size_t len);
esp_err_t ch1817_config_text(char *buf, size_t len);
esp_err_t dtmf_config_text(char *buf, size_t len);
esp_err_t tone_config_text(char *buf, size_t len);
esp_err_t recorder_config_text(char *buf, size_t len);
esp_err_t wav_info(const char *path, WaveInfo *info, char *buf, size_t len);

} // namespace app_audio_io
