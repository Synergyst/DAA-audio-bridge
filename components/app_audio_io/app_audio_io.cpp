#include "app_audio_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <sys/unistd.h>

#include "app_audio_buffers.hpp"
#include "app_audio_graph.hpp"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace app_audio_io {

static const char *TAG = "app_audio_io";
static constexpr int DAC_HOST = SPI2_HOST;
static constexpr int ADC_HOST = SPI3_HOST;
static constexpr uint32_t DEFAULT_RATE = 8000;
static constexpr uint32_t DEFAULT_ADC_CLOCK_HZ = 1800000;
static constexpr uint32_t DEFAULT_DAC_CLOCK_HZ = 20000000;
static constexpr double PI = 3.14159265358979323846;

static McpConfig s_cfg = {.dac_spi = {.sclk = -1, .mosi = -1, .miso = -1}, .adc_spi = {.sclk = -1, .mosi = -1, .miso = -1}, .dac_cs = {-1, -1, -1, -1}, .dac_count = 0, .adc_cs = {-1, -1, -1, -1}, .adc_count = 0, .sample_rate = DEFAULT_RATE, .buffer_frames = app_audio_buffers::DEFAULT_CAPACITY_FRAMES, .dac_wiring = {}, .adc_wiring = {}, .adc_driver = {}, .adc_protocol_feedback_required = {}, .adc_verification_level = {}};
static bool s_configured = false;
static bool s_running = false;
static bool s_custom_persisted_loaded = false;
static bool s_dac_bus_init = false;
static bool s_adc_bus_init = false;
static spi_device_handle_t s_dac_dev[MAX_MCP4922_DEVICES] = {};
static spi_device_handle_t s_adc_dev[MAX_MCP3202_DEVICES] = {};
static TaskHandle_t s_ri_task = nullptr;
static bool s_gpio_isr_service_installed = false;
static Ch1817Config s_ch1817_cfg = {.auto_pickup = false, .pickup_delay_ms = 0, .command = {0}};
static DtmfConfig s_dtmf_cfg = {.tone_ms = 120, .pause_ms = 80, .amplitude = 900};
static ToneConfig s_tone_cfg = {.frequency_hz = 1000, .duration_ms = 500, .amplitude = 1200};
static RecorderConfig s_rec_cfg = {.duration_ms = 3000, .default_path = "/call.wav"};
static RingCommandCallback s_ring_command_cb = nullptr;
static uint16_t s_last_adc_error_code = 0;
static size_t s_last_adc_error_index = 0;
static uint8_t s_last_adc_error_channel = 0;
static uint16_t s_last_adc_error_value = 0;
static uint16_t s_last_adc_ok_value = 0;
static uint16_t s_adc_min_value = 0x0fff;
static uint16_t s_adc_max_value = 0x0000;
static TaskHandle_t s_adc_task = nullptr;
static TaskHandle_t s_dac_task = nullptr;
static volatile bool s_adc_task_run = false;
static volatile bool s_dac_task_run = false;
static uint32_t s_adc_samples = 0;
static uint32_t s_dac_samples = 0;
static uint32_t s_adc_errors = 0;
static uint32_t s_dac_errors = 0;

struct MixerInput {
    bool used;
    char source[32];
    char sink[32];
    app_audio_buffers::TapHandle tap;
    size_t dac;
    uint8_t ch;
};
static MixerInput s_mixer_inputs[16] = {};

static bool gpio_used_in_dac(size_t index, int gpio)
{
    const auto &w = s_cfg.dac_wiring[index];
    return gpio == w.cs_gpio || gpio == w.sck_gpio || gpio == w.sdi_gpio || gpio == w.ldac_gpio || gpio == w.shdn_gpio || gpio == w.vrefa_gpio || gpio == w.vrefb_gpio || gpio == w.vouta_gpio || gpio == w.voutb_gpio;
}

static bool gpio_used_in_adc(size_t index, int gpio)
{
    const auto &w = s_cfg.adc_wiring[index];
    return gpio == w.cs_gpio || gpio == w.clk_gpio || gpio == w.di_gpio || gpio == w.do_gpio || gpio == w.ch0_gpio || gpio == w.ch1_gpio || gpio == w.vref_gpio;
}

static void clear_dac_wiring(Mcp4922Wiring &w)
{
    w = {.cs_gpio = -1, .sck_gpio = -1, .sdi_gpio = -1, .ldac_gpio = -1, .shdn_gpio = -1, .vrefa_gpio = -1, .vrefb_gpio = -1, .vouta_gpio = -1, .voutb_gpio = -1, .ldac_mcu_controlled = false, .shdn_mcu_controlled = false};
}

static void clear_adc_wiring(Mcp3202Wiring &w)
{
    w = {.cs_gpio = -1, .clk_gpio = -1, .di_gpio = -1, .do_gpio = -1, .ch0_gpio = -1, .ch1_gpio = -1, .vref_gpio = -1};
}

static bool wiring_gpio_valid_or_negative(int gpio)
{
    return gpio < 0 || is_valid_external_gpio(gpio);
}

bool is_valid_external_gpio(int gpio)
{
    static constexpr int VALID[] = {2,3,4,5,6,7,8,14,15,16,17,18,19,20,21,22,23,24,25,26,27,32,33,46,47,48,54};
    for (int valid : VALID) if (gpio == valid) return true;
    return false;
}

bool is_service_gpio(int gpio)
{
    if (gpio == CH1817_RI_GPIO || gpio == CH1817_OFFHK_GPIO) return true;
    if (s_configured) {
        if (gpio == s_cfg.dac_spi.sclk || gpio == s_cfg.dac_spi.mosi || gpio == s_cfg.dac_spi.miso) return true;
        if (gpio == s_cfg.adc_spi.sclk || gpio == s_cfg.adc_spi.mosi || gpio == s_cfg.adc_spi.miso) return true;
        for (size_t i = 0; i < s_cfg.dac_count; ++i) if (gpio_used_in_dac(i, gpio)) return true;
        for (size_t i = 0; i < s_cfg.adc_count; ++i) if (gpio_used_in_adc(i, gpio)) return true;
    }
    return false;
}

McpConfig default_config()
{
    McpConfig cfg = {};
    cfg.dac_spi = {.sclk = 26, .mosi = 27, .miso = -1};
    cfg.adc_spi = {.sclk = 20, .mosi = 21, .miso = 22};
    cfg.dac_cs[0] = 32;
    cfg.dac_count = 1;
    cfg.adc_cs[0] = 54;
    cfg.adc_count = 1;
    cfg.sample_rate = DEFAULT_RATE;
    cfg.buffer_frames = app_audio_buffers::DEFAULT_CAPACITY_FRAMES;
    clear_dac_wiring(cfg.dac_wiring[0]);
    clear_adc_wiring(cfg.adc_wiring[0]);
    cfg.dac_wiring[0].cs_gpio = 32;
    cfg.dac_wiring[0].sck_gpio = 26;
    cfg.dac_wiring[0].sdi_gpio = 27;
    cfg.dac_wiring[0].ldac_gpio = -1;
    cfg.dac_wiring[0].shdn_gpio = -1;
    cfg.dac_wiring[0].vrefa_gpio = -1;
    cfg.dac_wiring[0].vrefb_gpio = -1;
    cfg.dac_wiring[0].vouta_gpio = -1;
    cfg.dac_wiring[0].voutb_gpio = -1;
    cfg.dac_wiring[0].ldac_mcu_controlled = false;
    cfg.dac_wiring[0].shdn_mcu_controlled = false;
    cfg.adc_wiring[0].cs_gpio = 54;
    cfg.adc_wiring[0].clk_gpio = 20;
    cfg.adc_wiring[0].di_gpio = 21;
    cfg.adc_wiring[0].do_gpio = 22;
    cfg.adc_wiring[0].ch0_gpio = -1;
    cfg.adc_wiring[0].ch1_gpio = -1;
    cfg.adc_wiring[0].vref_gpio = -1;
    cfg.adc_driver[0] = AdcDriver::MCP3202;
    cfg.adc_protocol_feedback_required[0] = true;
    cfg.adc_verification_level[0] = VerificationLevel::SpiRead;
    return cfg;
}

static bool valid_cs_array(const int *pins, size_t count, size_t max)
{
    if (count > max) return false;
    for (size_t i = 0; i < count; ++i) if (!is_valid_external_gpio(pins[i])) return false;
    return true;
}

McpConfig current_config()
{
    return s_cfg;
}

static void rebuild_spi_from_wiring(McpConfig &cfg)
{
    if (cfg.dac_count > 0) {
        cfg.dac_spi.sclk = cfg.dac_wiring[0].sck_gpio;
        cfg.dac_spi.mosi = cfg.dac_wiring[0].sdi_gpio;
        cfg.dac_spi.miso = -1;
        for (size_t i = 0; i < cfg.dac_count && i < MAX_MCP4922_DEVICES; ++i) cfg.dac_cs[i] = cfg.dac_wiring[i].cs_gpio;
    }
    if (cfg.adc_count > 0) {
        cfg.adc_spi.sclk = cfg.adc_wiring[0].clk_gpio;
        cfg.adc_spi.mosi = cfg.adc_wiring[0].di_gpio;
        cfg.adc_spi.miso = cfg.adc_wiring[0].do_gpio;
        for (size_t i = 0; i < cfg.adc_count && i < MAX_MCP3202_DEVICES; ++i) cfg.adc_cs[i] = cfg.adc_wiring[i].cs_gpio;
    }
}

static bool validate_gpio_array_unique(const McpConfig &cfg)
{
    for (size_t i = 0; i < cfg.dac_count; ++i) {
        for (size_t j = 0; j < cfg.adc_count; ++j) {
            const int dac_pins[] = {cfg.dac_wiring[i].cs_gpio, cfg.dac_wiring[i].sck_gpio, cfg.dac_wiring[i].sdi_gpio, cfg.dac_wiring[i].ldac_gpio, cfg.dac_wiring[i].shdn_gpio, cfg.dac_wiring[i].vrefa_gpio, cfg.dac_wiring[i].vrefb_gpio, cfg.dac_wiring[i].vouta_gpio, cfg.dac_wiring[i].voutb_gpio};
            const int adc_pins[] = {cfg.adc_wiring[j].cs_gpio, cfg.adc_wiring[j].clk_gpio, cfg.adc_wiring[j].di_gpio, cfg.adc_wiring[j].do_gpio, cfg.adc_wiring[j].ch0_gpio, cfg.adc_wiring[j].ch1_gpio, cfg.adc_wiring[j].vref_gpio};
            for (int dp : dac_pins) {
                if (dp < 0) continue;
                for (int ap : adc_pins) if (dp == ap) return false;
            }
        }
    }
    return true;
}

static bool validate_wiring_gpio_set(const Mcp4922Wiring &w)
{
    return wiring_gpio_valid_or_negative(w.cs_gpio) && wiring_gpio_valid_or_negative(w.sck_gpio) && wiring_gpio_valid_or_negative(w.sdi_gpio) && wiring_gpio_valid_or_negative(w.ldac_gpio) && wiring_gpio_valid_or_negative(w.shdn_gpio) && wiring_gpio_valid_or_negative(w.vrefa_gpio) && wiring_gpio_valid_or_negative(w.vrefb_gpio) && wiring_gpio_valid_or_negative(w.vouta_gpio) && wiring_gpio_valid_or_negative(w.voutb_gpio);
}

static bool validate_wiring_gpio_set(const Mcp3202Wiring &w)
{
    return wiring_gpio_valid_or_negative(w.cs_gpio) && wiring_gpio_valid_or_negative(w.clk_gpio) && wiring_gpio_valid_or_negative(w.di_gpio) && wiring_gpio_valid_or_negative(w.do_gpio) && wiring_gpio_valid_or_negative(w.ch0_gpio) && wiring_gpio_valid_or_negative(w.ch1_gpio) && wiring_gpio_valid_or_negative(w.vref_gpio);
}

static bool wiring_matches_spi(const Mcp4922Wiring &w, const SpiPins &spi)
{
    return spi.sclk == w.sck_gpio && spi.mosi == w.sdi_gpio;
}

static bool wiring_matches_spi(const Mcp3202Wiring &w, const SpiPins &spi)
{
    return spi.sclk == w.clk_gpio && spi.mosi == w.di_gpio && spi.miso == w.do_gpio;
}

static void ensure_signal_buses()
{
    app_audio_buffers::BusHandle bus;
    app_audio_buffers::create_bus("tone.source", app_audio_buffers::Format{.sample_rate = s_cfg.sample_rate, .channels = 1}, s_cfg.buffer_frames, &bus);
    app_audio_buffers::create_bus("dtmf.source", app_audio_buffers::Format{.sample_rate = s_cfg.sample_rate, .channels = 1}, s_cfg.buffer_frames, &bus);
    app_audio_graph::register_port("tone.source", app_audio_graph::PortDirection::SOURCE);
    app_audio_graph::register_port("dtmf.source", app_audio_graph::PortDirection::SOURCE);
    app_audio_graph::set_port_enabled("tone.source", true);
    app_audio_graph::set_port_enabled("dtmf.source", true);
}

static bool parse_dac_sink(const char *sink, size_t *dac, uint8_t *ch)
{
    unsigned d = 0, c = 0;
    if (!sink || sscanf(sink, "dac%u.ch%u", &d, &c) != 2 || c > 1) return false;
    *dac = d;
    *ch = static_cast<uint8_t>(c);
    return true;
}

static void adc_task(void *arg)
{
    (void)arg;
    const uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    const int64_t period_us = 1000000LL / rate;
    int64_t next = esp_timer_get_time();
    while (s_adc_task_run) {
        for (size_t a = 0; a < s_cfg.adc_count; ++a) {
            for (uint8_t ch = 0; ch < 2; ++ch) {
                uint16_t raw = 2048;
                if (adc_read(a, ch, &raw) == ESP_OK) {
                    char name[32];
                    snprintf(name, sizeof(name), "adc%u.ch%u", static_cast<unsigned>(a), ch);
                    app_audio_buffers::BusHandle bus = app_audio_buffers::find_bus(name);
                    if (bus >= 0) {
                        app_audio_buffers::sample_t sample = static_cast<app_audio_buffers::sample_t>((static_cast<int>(raw) - 2048) << 4);
                        app_audio_buffers::write(bus, &sample, 1);
                        ++s_adc_samples;
                    }
                } else {
                    ++s_adc_errors;
                }
            }
        }
        next += period_us;
        int64_t delay = next - esp_timer_get_time();
        if (delay > 1000) {
            vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(delay / 1000)));
        } else if (delay > 0) {
            esp_rom_delay_us(static_cast<uint32_t>(delay));
            vTaskDelay(1);
        } else {
            next = esp_timer_get_time();
            vTaskDelay(1);
        }
    }
    s_adc_task = nullptr;
    vTaskDelete(nullptr);
}

static void dac_task(void *arg)
{
    (void)arg;
    const uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    const int64_t period_us = 1000000LL / rate;
    int64_t next = esp_timer_get_time();
    while (s_dac_task_run) {
        for (size_t d = 0; d < s_cfg.dac_count; ++d) {
            for (uint8_t ch = 0; ch < 2; ++ch) {
                int mix = 0;
                int active = 0;
                for (auto &in : s_mixer_inputs) {
                    if (!in.used || in.dac != d || in.ch != ch) continue;
                    app_audio_buffers::sample_t sample = 0;
                    size_t got = 0;
                    if (app_audio_buffers::read(in.tap, &sample, 1, &got) == ESP_OK && got) {
                        mix += sample;
                        ++active;
                    }
                }
                if (mix > 32767) mix = 32767;
                if (mix < -32768) mix = -32768;
                uint16_t out = static_cast<uint16_t>((mix >> 4) + 2048);
                if (active == 0) out = 2048;
                if (dac_write(d, ch, out) == ESP_OK) ++s_dac_samples; else ++s_dac_errors;
            }
        }
        next += period_us;
        int64_t delay = next - esp_timer_get_time();
        if (delay > 1000) {
            vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(delay / 1000)));
        } else if (delay > 0) {
            esp_rom_delay_us(static_cast<uint32_t>(delay));
            vTaskDelay(1);
        } else {
            next = esp_timer_get_time();
            vTaskDelay(1);
        }
    }
    s_dac_task = nullptr;
    vTaskDelete(nullptr);
}

static esp_err_t init_spi()
{
    if (!s_dac_bus_init && s_cfg.dac_count) {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = s_cfg.dac_spi.mosi;
        buscfg.miso_io_num = s_cfg.dac_spi.miso;
        buscfg.sclk_io_num = s_cfg.dac_spi.sclk;
        buscfg.quadwp_io_num = -1;
        buscfg.quadhd_io_num = -1;
        buscfg.max_transfer_sz = 4;
        esp_err_t err = spi_bus_initialize(static_cast<spi_host_device_t>(DAC_HOST), &buscfg, SPI_DMA_DISABLED);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
        s_dac_bus_init = true;
        for (size_t i = 0; i < s_cfg.dac_count; ++i) {
            spi_device_interface_config_t devcfg = {};
            devcfg.clock_speed_hz = DEFAULT_DAC_CLOCK_HZ;
            devcfg.mode = 0;
            devcfg.spics_io_num = s_cfg.dac_cs[i];
            devcfg.queue_size = 1;
            devcfg.command_bits = 0;
            devcfg.address_bits = 0;
            devcfg.dummy_bits = 0;
            ESP_RETURN_ON_ERROR(spi_bus_add_device(static_cast<spi_host_device_t>(DAC_HOST), &devcfg, &s_dac_dev[i]), TAG, "add DAC SPI dev failed");
        }
    }
    if (!s_adc_bus_init && s_cfg.adc_count) {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = s_cfg.adc_spi.mosi;
        buscfg.miso_io_num = s_cfg.adc_spi.miso;
        buscfg.sclk_io_num = s_cfg.adc_spi.sclk;
        buscfg.quadwp_io_num = -1;
        buscfg.quadhd_io_num = -1;
        buscfg.max_transfer_sz = 4;
        esp_err_t err = spi_bus_initialize(static_cast<spi_host_device_t>(ADC_HOST), &buscfg, SPI_DMA_DISABLED);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
        s_adc_bus_init = true;
        for (size_t i = 0; i < s_cfg.adc_count; ++i) {
            spi_device_interface_config_t devcfg = {};
            devcfg.clock_speed_hz = DEFAULT_ADC_CLOCK_HZ;
            devcfg.mode = 0;
            devcfg.spics_io_num = s_cfg.adc_cs[i];
            devcfg.queue_size = 1;
            devcfg.command_bits = 0;
            devcfg.address_bits = 0;
            devcfg.dummy_bits = 0;
            ESP_RETURN_ON_ERROR(spi_bus_add_device(static_cast<spi_host_device_t>(ADC_HOST), &devcfg, &s_adc_dev[i]), TAG, "add ADC SPI dev failed");
        }
    }
    return ESP_OK;
}

static void IRAM_ATTR ri_isr(void *arg)
{
    (void)arg;
    BaseType_t hp = pdFALSE;
    if (s_ri_task) vTaskNotifyGiveFromISR(s_ri_task, &hp);
    if (hp) portYIELD_FROM_ISR();
}

static void ri_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!ch1817_ring_active()) continue;
        ESP_LOGI(TAG, "CH1817 RI active low ring detected");
        if (s_ch1817_cfg.command[0]) {
            if (s_ring_command_cb) s_ring_command_cb(s_ch1817_cfg.command);
            else ESP_LOGW(TAG, "CH1817 configured command pending but no callback registered: %s", s_ch1817_cfg.command);
        }
        if (s_ch1817_cfg.auto_pickup) {
            vTaskDelay(pdMS_TO_TICKS(s_ch1817_cfg.pickup_delay_ms));
            ch1817_answer_safe(false);
        }
    }
}

esp_err_t ch1817_start()
{
    return ch1817_init();
}

esp_err_t ch1817_stop()
{
    return ch1817_set_offhook(false);
}

esp_err_t ch1817_init()
{
    gpio_reset_pin(static_cast<gpio_num_t>(CH1817_RI_GPIO));
    gpio_reset_pin(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO));

    gpio_config_t in = {};
    in.pin_bit_mask = 1ULL << CH1817_RI_GPIO;
    in.mode = GPIO_MODE_INPUT;
    in.pull_up_en = GPIO_PULLUP_ENABLE;
    in.pull_down_en = GPIO_PULLDOWN_DISABLE;
    in.intr_type = GPIO_INTR_NEGEDGE;
    ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "RI gpio config failed");

    gpio_config_t out = {};
    out.pin_bit_mask = 1ULL << CH1817_OFFHK_GPIO;
    out.mode = GPIO_MODE_OUTPUT;
    out.pull_up_en = GPIO_PULLUP_DISABLE;
    out.pull_down_en = GPIO_PULLDOWN_DISABLE;
    out.intr_type = GPIO_INTR_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "OFFHK gpio config failed");
    gpio_set_level(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO), 0);

    if (!s_ri_task) xTaskCreate(ri_task, "ch1817_ri", 4096, nullptr, 5, &s_ri_task);
    if (!s_gpio_isr_service_installed) {
        esp_err_t isr = gpio_install_isr_service(0);
        if (isr != ESP_OK && isr != ESP_ERR_INVALID_STATE) return isr;
        s_gpio_isr_service_installed = true;
    }
    gpio_isr_handler_remove(static_cast<gpio_num_t>(CH1817_RI_GPIO));
    return gpio_isr_handler_add(static_cast<gpio_num_t>(CH1817_RI_GPIO), ri_isr, nullptr);
}

esp_err_t ch1817_set_offhook(bool offhook)
{
    gpio_set_direction(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO), GPIO_MODE_OUTPUT);
    gpio_set_drive_capability(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO), GPIO_DRIVE_CAP_3);
    return gpio_set_level(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO), offhook ? 1 : 0);
}

int ch1817_offhook_level()
{
    return gpio_get_level(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO));
}

bool ch1817_ring_active()
{
    return gpio_get_level(static_cast<gpio_num_t>(CH1817_RI_GPIO)) == 0;
}

esp_err_t ch1817_answer_safe(bool force)
{
    if (ch1817_ring_active() && !force) return ESP_ERR_INVALID_STATE;
    return ch1817_set_offhook(true);
}

esp_err_t ch1817_configure(const Ch1817Config &cfg)
{
    s_ch1817_cfg = cfg;
    s_ch1817_cfg.command[sizeof(s_ch1817_cfg.command) - 1] = 0;
    return ESP_OK;
}

Ch1817Config ch1817_config()
{
    return s_ch1817_cfg;
}

esp_err_t ch1817_set_ring_command_callback(RingCommandCallback cb)
{
    s_ring_command_cb = cb;
    return ESP_OK;
}

static void save_wiring_to_nvs(nvs_handle_t nvs)
{
    nvs_set_u32(nvs, "dac_count", s_cfg.dac_count);
    nvs_set_u32(nvs, "adc_count", s_cfg.adc_count);
    nvs_set_u32(nvs, "sample_rate", s_cfg.sample_rate);
    nvs_set_u32(nvs, "buffer_frames", s_cfg.buffer_frames);
    for (size_t i = 0; i < s_cfg.dac_count; ++i) {
        char key[32];
        snprintf(key, sizeof(key), "dac%u", static_cast<unsigned>(i));
        nvs_set_blob(nvs, key, &s_cfg.dac_wiring[i], sizeof(s_cfg.dac_wiring[i]));
    }
    for (size_t i = 0; i < s_cfg.adc_count; ++i) {
        char key[32];
        snprintf(key, sizeof(key), "adc%u", static_cast<unsigned>(i));
        nvs_set_blob(nvs, key, &s_cfg.adc_wiring[i], sizeof(s_cfg.adc_wiring[i]));
        snprintf(key, sizeof(key), "adcd%u", static_cast<unsigned>(i));
        uint8_t driver = static_cast<uint8_t>(s_cfg.adc_driver[i]);
        nvs_set_u8(nvs, key, driver);
        snprintf(key, sizeof(key), "adcpf%u", static_cast<unsigned>(i));
        nvs_set_u8(nvs, key, s_cfg.adc_protocol_feedback_required[i] ? 1 : 0);
        snprintf(key, sizeof(key), "adcv%u", static_cast<unsigned>(i));
        nvs_set_u8(nvs, key, static_cast<uint8_t>(s_cfg.adc_verification_level[i]));
    }
}

static void load_wiring_from_nvs(nvs_handle_t nvs)
{
    uint32_t u32 = 0;
    bool has_wiring = false;
    if (nvs_get_u32(nvs, "dac_count", &u32) == ESP_OK) {
        s_cfg.dac_count = std::min<size_t>(u32, MAX_MCP4922_DEVICES);
        has_wiring = true;
    }
    if (nvs_get_u32(nvs, "adc_count", &u32) == ESP_OK) {
        s_cfg.adc_count = std::min<size_t>(u32, MAX_MCP3202_DEVICES);
        has_wiring = true;
    }
    if (nvs_get_u32(nvs, "sample_rate", &u32) == ESP_OK) s_cfg.sample_rate = u32 ? u32 : DEFAULT_RATE;
    if (nvs_get_u32(nvs, "buffer_frames", &u32) == ESP_OK) s_cfg.buffer_frames = u32 ? u32 : app_audio_buffers::DEFAULT_CAPACITY_FRAMES;
    for (size_t i = 0; i < s_cfg.dac_count; ++i) {
        char key[32];
        size_t len = sizeof(s_cfg.dac_wiring[i]);
        snprintf(key, sizeof(key), "dac%u", static_cast<unsigned>(i));
        if (nvs_get_blob(nvs, key, &s_cfg.dac_wiring[i], &len) == ESP_OK) has_wiring = true;
    }
    for (size_t i = 0; i < s_cfg.adc_count; ++i) {
        char key[32];
        size_t len = sizeof(s_cfg.adc_wiring[i]);
        snprintf(key, sizeof(key), "adc%u", static_cast<unsigned>(i));
        if (nvs_get_blob(nvs, key, &s_cfg.adc_wiring[i], &len) == ESP_OK) has_wiring = true;
        snprintf(key, sizeof(key), "adcd%u", static_cast<unsigned>(i));
        uint8_t driver = 0;
        if (nvs_get_u8(nvs, key, &driver) == ESP_OK) s_cfg.adc_driver[i] = static_cast<AdcDriver>(driver);
        else s_cfg.adc_driver[i] = AdcDriver::MCP3202;
        snprintf(key, sizeof(key), "adcpf%u", static_cast<unsigned>(i));
        uint8_t feedback = 1;
        if (nvs_get_u8(nvs, key, &feedback) == ESP_OK) s_cfg.adc_protocol_feedback_required[i] = feedback != 0;
        else s_cfg.adc_protocol_feedback_required[i] = true;
        snprintf(key, sizeof(key), "adcv%u", static_cast<unsigned>(i));
        uint8_t verify = static_cast<uint8_t>(VerificationLevel::SpiRead);
        if (nvs_get_u8(nvs, key, &verify) == ESP_OK) s_cfg.adc_verification_level[i] = static_cast<VerificationLevel>(verify);
        else s_cfg.adc_verification_level[i] = VerificationLevel::SpiRead;
    }
    if (has_wiring) {
        rebuild_spi_from_wiring(s_cfg);
        s_custom_persisted_loaded = true;
        s_configured = true;
    }
}

esp_err_t save_configs()
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("audio", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    nvs_set_u32(nvs, "dtmf_tone", s_dtmf_cfg.tone_ms);
    nvs_set_u32(nvs, "dtmf_pause", s_dtmf_cfg.pause_ms);
    nvs_set_u16(nvs, "dtmf_amp", s_dtmf_cfg.amplitude);
    nvs_set_u32(nvs, "tone_freq", s_tone_cfg.frequency_hz);
    nvs_set_u32(nvs, "tone_ms", s_tone_cfg.duration_ms);
    nvs_set_u16(nvs, "tone_amp", s_tone_cfg.amplitude);
    nvs_set_u32(nvs, "rec_ms", s_rec_cfg.duration_ms);
    nvs_set_str(nvs, "rec_path", s_rec_cfg.default_path);
    nvs_set_u8(nvs, "ch_auto", s_ch1817_cfg.auto_pickup ? 1 : 0);
    nvs_set_u32(nvs, "ch_delay", s_ch1817_cfg.pickup_delay_ms);
    nvs_set_str(nvs, "ch_cmd", s_ch1817_cfg.command);
    save_wiring_to_nvs(nvs);
    err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

esp_err_t config_init()
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("audio", NVS_READONLY, &nvs);
    if (err != ESP_OK) return ESP_OK;
    uint32_t u32;
    uint16_t u16;
    uint8_t u8;
    if (nvs_get_u32(nvs, "dtmf_tone", &u32) == ESP_OK) s_dtmf_cfg.tone_ms = u32;
    if (nvs_get_u32(nvs, "dtmf_pause", &u32) == ESP_OK) s_dtmf_cfg.pause_ms = u32;
    if (nvs_get_u16(nvs, "dtmf_amp", &u16) == ESP_OK) s_dtmf_cfg.amplitude = u16;
    if (nvs_get_u32(nvs, "tone_freq", &u32) == ESP_OK) s_tone_cfg.frequency_hz = u32;
    if (nvs_get_u32(nvs, "tone_ms", &u32) == ESP_OK) s_tone_cfg.duration_ms = u32;
    if (nvs_get_u16(nvs, "tone_amp", &u16) == ESP_OK) s_tone_cfg.amplitude = u16;
    if (nvs_get_u32(nvs, "rec_ms", &u32) == ESP_OK) s_rec_cfg.duration_ms = u32;
    size_t len = sizeof(s_rec_cfg.default_path);
    nvs_get_str(nvs, "rec_path", s_rec_cfg.default_path, &len);
    if (nvs_get_u8(nvs, "ch_auto", &u8) == ESP_OK) s_ch1817_cfg.auto_pickup = u8 != 0;
    if (nvs_get_u32(nvs, "ch_delay", &u32) == ESP_OK) s_ch1817_cfg.pickup_delay_ms = u32;
    len = sizeof(s_ch1817_cfg.command);
    nvs_get_str(nvs, "ch_cmd", s_ch1817_cfg.command, &len);
    load_wiring_from_nvs(nvs);
    nvs_close(nvs);
    return ESP_OK;
}

esp_err_t configure_dtmf(const DtmfConfig &cfg) { s_dtmf_cfg = cfg; return save_configs(); }
esp_err_t configure_tone(const ToneConfig &cfg) { s_tone_cfg = cfg; return save_configs(); }
esp_err_t configure_recorder(const RecorderConfig &cfg) { s_rec_cfg = cfg; s_rec_cfg.default_path[sizeof(s_rec_cfg.default_path)-1] = 0; return save_configs(); }
DtmfConfig dtmf_config() { return s_dtmf_cfg; }
ToneConfig tone_config() { return s_tone_cfg; }
RecorderConfig recorder_config() { return s_rec_cfg; }

esp_err_t mcp_config_text(char *buf, size_t len)
{
    snprintf(buf, len, "configured=%s\nrunning=%s\ndac_count=%u\nadc_count=%u\nsample_rate=%u\ndac_spi=sclk:%d mosi:%d miso:%d cs0:%d\nadc_spi=sclk:%d mosi:%d miso:%d cs0:%d\n", s_configured?"yes":"no", s_running?"yes":"no", (unsigned)s_cfg.dac_count, (unsigned)s_cfg.adc_count, (unsigned)s_cfg.sample_rate, s_cfg.dac_spi.sclk, s_cfg.dac_spi.mosi, s_cfg.dac_spi.miso, s_cfg.dac_cs[0], s_cfg.adc_spi.sclk, s_cfg.adc_spi.mosi, s_cfg.adc_spi.miso, s_cfg.adc_cs[0]);
    return ESP_OK;
}

esp_err_t audio_io_validate_text(char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    size_t attached_routes = 0;
    for (const auto &in : s_mixer_inputs) {
        if (in.used) ++attached_routes;
    }
    snprintf(buf, len,
             "validation=%s\nconfigured=%s\nrunning=%s\ndac_bus_initialized=%s\nadc_bus_initialized=%s\nri_task=%s\ngpio_isr_service=%s\nadc_task=%s\ndac_task=%s\nattached_routes=%u\nadc_samples=%u\nadc_errors=%u\ndac_samples=%u\ndac_errors=%u\n",
             s_configured ? "pass" : "fail",
             s_configured ? "yes" : "no",
             s_running ? "yes" : "no",
             s_dac_bus_init ? "yes" : "no",
             s_adc_bus_init ? "yes" : "no",
             s_ri_task ? "yes" : "no",
             s_gpio_isr_service_installed ? "yes" : "no",
             s_adc_task_run ? "yes" : "no",
             s_dac_task_run ? "yes" : "no",
             (unsigned)attached_routes,
             (unsigned)s_adc_samples,
             (unsigned)s_adc_errors,
             (unsigned)s_dac_samples,
             (unsigned)s_dac_errors);
    return s_configured ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void summarize_dac_wiring(size_t index, char *buf, size_t len)
{
    const auto &w = s_cfg.dac_wiring[index];
    snprintf(buf, len,
             "driver=mcp4922\nindex=%u\ncs_gpio=%d\nsck_gpio=%d\nsdi_gpio=%d\nldac_gpio=%d\nshdn_gpio=%d\nvrefa_gpio=%d\nvrefb_gpio=%d\nvouta_gpio=%d\nvoutb_gpio=%d\nldac_mcu_controlled=%s\nshdn_mcu_controlled=%s\n",
             (unsigned)index, w.cs_gpio, w.sck_gpio, w.sdi_gpio, w.ldac_gpio, w.shdn_gpio, w.vrefa_gpio, w.vrefb_gpio, w.vouta_gpio, w.voutb_gpio, w.ldac_mcu_controlled ? "yes" : "no", w.shdn_mcu_controlled ? "yes" : "no");
}

static const char *adc_driver_name(AdcDriver driver)
{
    return driver == AdcDriver::MCP3002 ? "mcp3002" : "mcp3202";
}

static const char *verification_level_name(VerificationLevel level)
{
    return level == VerificationLevel::SpiRead ? "spi-read" : "driver-only";
}

static void summarize_adc_wiring(size_t index, char *buf, size_t len)
{
    const auto &w = s_cfg.adc_wiring[index];
    snprintf(buf, len,
             "driver=%s\nindex=%u\ncs_gpio=%d\nclk_gpio=%d\ndi_gpio=%d\ndo_gpio=%d\nch0_gpio=%d\nch1_gpio=%d\nvref_gpio=%d\nverification_level=%s\nprotocol_feedback_required=%s\n",
             adc_driver_name(s_cfg.adc_driver[index]),
             (unsigned)index, w.cs_gpio, w.clk_gpio, w.di_gpio, w.do_gpio, w.ch0_gpio, w.ch1_gpio, w.vref_gpio,
             verification_level_name(s_cfg.adc_verification_level[index]),
             s_cfg.adc_protocol_feedback_required[index] ? "yes" : "no");
}

esp_err_t mcp3202_device_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.adc_count) return ESP_ERR_NOT_FOUND;
    summarize_adc_wiring(index, buf, len);
    size_t used = strlen(buf);
    snprintf(buf + used, len > used ? len - used : 0,
             "configured=%s\nrunning=%s\nbus_initialized=%s\ndevice_ready=%s\nlast_error_code=0x%04x\nlast_error_index=%u\nlast_error_channel=%u\nlast_error_value=%u\nlast_ok_value=%u\nmin_value=%u\nmax_value=%u\n",
             s_configured ? "yes" : "no",
             s_running ? "yes" : "no",
             s_adc_bus_init ? "yes" : "no",
             s_adc_dev[index] ? "yes" : "no",
             (unsigned)s_last_adc_error_code,
             (unsigned)s_last_adc_error_index,
             (unsigned)s_last_adc_error_channel,
             (unsigned)s_last_adc_error_value,
             (unsigned)s_last_adc_ok_value,
             (unsigned)s_adc_min_value,
             (unsigned)s_adc_max_value);
    return ESP_OK;
}

esp_err_t mcp3202_validate_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.adc_count) return ESP_ERR_NOT_FOUND;
    bool protocol_ready = s_adc_bus_init && s_adc_dev[index] && s_cfg.adc_spi.mosi >= 0 && s_cfg.adc_spi.miso >= 0;
    bool read_ok = false;
    uint16_t value = 0;
    esp_err_t read_err = ESP_ERR_INVALID_STATE;
    if (protocol_ready && s_running) {
        read_err = adc_read(index, 0, &value);
        read_ok = (read_err == ESP_OK);
        if (!read_ok) {
            s_last_adc_error_code = static_cast<uint16_t>(read_err & 0xffff);
            s_last_adc_error_index = index;
            s_last_adc_error_channel = 0;
            s_last_adc_error_value = value;
        }
    }
    snprintf(buf, len,
             "driver=mcp3202\nindex=%u\nvalidation=%s\nprotocol_feedback_required=%s\nverification_level=%s\nmosi_wired=%s\nmiso_wired=%s\nbus_initialized=%s\ndevice_ready=%s\nrunning=%s\nread_test=%s\nread_err=%s\nread_value=%u\n",
             (unsigned)index,
             read_ok ? "pass" : "fail",
             s_cfg.adc_protocol_feedback_required[index] ? "yes" : "no",
             verification_level_name(s_cfg.adc_verification_level[index]),
             s_cfg.adc_spi.mosi >= 0 ? "yes" : "no",
             s_cfg.adc_spi.miso >= 0 ? "yes" : "no",
             s_adc_bus_init ? "yes" : "no",
             s_adc_dev[index] ? "yes" : "no",
             s_running ? "yes" : "no",
             read_ok ? "pass" : "fail",
             esp_err_to_name(read_err),
             (unsigned)value);
    return read_ok ? ESP_OK : (protocol_ready ? read_err : ESP_ERR_INVALID_STATE);
}

esp_err_t mcp3002_device_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.adc_count || s_cfg.adc_driver[index] != AdcDriver::MCP3002) return ESP_ERR_NOT_FOUND;
    summarize_adc_wiring(index, buf, len);
    size_t used = strlen(buf);
    snprintf(buf + used, len > used ? len - used : 0,
             "configured=%s\nrunning=%s\nbus_initialized=%s\ndevice_ready=%s\nresolution_bits=10\nlast_error_code=0x%04x\nlast_ok_value=%u\nmin_value=%u\nmax_value=%u\n",
             s_configured ? "yes" : "no", s_running ? "yes" : "no", s_adc_bus_init ? "yes" : "no", s_adc_dev[index] ? "yes" : "no", (unsigned)s_last_adc_error_code, (unsigned)s_last_adc_ok_value, (unsigned)s_adc_min_value, (unsigned)s_adc_max_value);
    return ESP_OK;
}

esp_err_t mcp3002_validate_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.adc_count || s_cfg.adc_driver[index] != AdcDriver::MCP3002) return ESP_ERR_NOT_FOUND;
    bool protocol_ready = s_adc_bus_init && s_adc_dev[index] && s_cfg.adc_spi.mosi >= 0 && s_cfg.adc_spi.miso >= 0;
    uint16_t value = 0;
    esp_err_t read_err = (protocol_ready && s_running) ? adc_read(index, 0, &value) : ESP_ERR_INVALID_STATE;
    snprintf(buf, len, "driver=mcp3002\nindex=%u\nvalidation=%s\nprotocol_feedback_required=%s\nverification_level=%s\nresolution_bits=10\nread_err=%s\nread_value=%u\n", (unsigned)index, read_err == ESP_OK ? "pass" : "fail", s_cfg.adc_protocol_feedback_required[index] ? "yes" : "no", verification_level_name(s_cfg.adc_verification_level[index]), esp_err_to_name(read_err), (unsigned)value);
    return read_err;
}

esp_err_t mcp4922_device_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.dac_count) return ESP_ERR_NOT_FOUND;
    summarize_dac_wiring(index, buf, len);
    size_t used = strlen(buf);
    snprintf(buf + used, len > used ? len - used : 0,
             "configured=%s\nrunning=%s\nbus_initialized=%s\ndevice_ready=%s\nverification_level=driver-only\nprotocol_feedback_required=no\n",
             s_configured ? "yes" : "no",
             s_running ? "yes" : "no",
             s_dac_bus_init ? "yes" : "no",
             s_dac_dev[index] ? "yes" : "no");
    return ESP_OK;
}

esp_err_t mcp4922_validate_text(size_t index, char *buf, size_t len)
{
    if (!buf || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured || index >= s_cfg.dac_count) return ESP_ERR_NOT_FOUND;
    bool write_path_ready = s_dac_bus_init && s_dac_dev[index] && s_cfg.dac_spi.mosi >= 0;
    bool wiring_ok = validate_wiring_gpio_set(s_cfg.dac_wiring[index]) && wiring_matches_spi(s_cfg.dac_wiring[index], s_cfg.dac_spi);
    snprintf(buf, len,
             "driver=mcp4922\nindex=%u\nvalidation=%s\nprotocol_feedback_required=no\nverification_level=driver-only\nmosi_wired=%s\nmiso_wired=%s\nbus_initialized=%s\ndevice_ready=%s\nwrite_path_ready=%s\n",
             (unsigned)index,
             wiring_ok ? "pass" : "fail",
             s_cfg.dac_spi.mosi >= 0 ? "yes" : "no",
             s_cfg.dac_spi.miso >= 0 ? "yes" : "no",
             s_dac_bus_init ? "yes" : "no",
             s_dac_dev[index] ? "yes" : "no",
             write_path_ready ? "yes" : "no");
    return wiring_ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ch1817_config_text(char *buf, size_t len)
{
    snprintf(buf, len, "ri_gpio=%d\noffhk_gpio=%d\nri=%s\noffhook_level=%d\nauto_pickup=%s\npickup_delay_ms=%u\ncommand=%s\n", CH1817_RI_GPIO, CH1817_OFFHK_GPIO, ch1817_ring_active()?"ringing":"idle", gpio_get_level(static_cast<gpio_num_t>(CH1817_OFFHK_GPIO)), s_ch1817_cfg.auto_pickup?"yes":"no", (unsigned)s_ch1817_cfg.pickup_delay_ms, s_ch1817_cfg.command);
    return ESP_OK;
}

esp_err_t dtmf_config_text(char *buf, size_t len)
{
    snprintf(buf, len, "tone_ms=%u\npause_ms=%u\namplitude=%u\n", (unsigned)s_dtmf_cfg.tone_ms, (unsigned)s_dtmf_cfg.pause_ms, (unsigned)s_dtmf_cfg.amplitude);
    return ESP_OK;
}

esp_err_t tone_config_text(char *buf, size_t len)
{
    snprintf(buf, len, "frequency_hz=%u\nduration_ms=%u\namplitude=%u\n", (unsigned)s_tone_cfg.frequency_hz, (unsigned)s_tone_cfg.duration_ms, (unsigned)s_tone_cfg.amplitude);
    return ESP_OK;
}

esp_err_t recorder_config_text(char *buf, size_t len)
{
    snprintf(buf, len, "duration_ms=%u\ndefault_path=%s\n", (unsigned)s_rec_cfg.duration_ms, s_rec_cfg.default_path);
    return ESP_OK;
}

esp_err_t wav_info(const char *path, WaveInfo *info, char *buf, size_t len)
{
    if (!path || !info || !buf || len == 0) return ESP_ERR_INVALID_ARG;
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(buf, len, "path=%s\nvalid=no\nerror=open_failed\n", path);
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t hdr[44] = {};
    size_t got = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (got < sizeof(hdr) || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        snprintf(buf, len, "path=%s\nvalid=no\nerror=bad_header\n", path);
        return ESP_ERR_INVALID_STATE;
    }
    info->valid = true;
    info->channels = static_cast<uint16_t>(hdr[22] | (hdr[23] << 8));
    info->sample_rate = static_cast<uint32_t>(hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | (hdr[27] << 24));
    info->bits_per_sample = static_cast<uint16_t>(hdr[34] | (hdr[35] << 8));
    info->data_bytes = static_cast<uint32_t>(hdr[40] | (hdr[41] << 8) | (hdr[42] << 16) | (hdr[43] << 24));
    snprintf(buf, len, "path=%s\nvalid=yes\nsample_rate=%u\nchannels=%u\nbits_per_sample=%u\ndata_bytes=%u\n", path, (unsigned)info->sample_rate, (unsigned)info->channels, (unsigned)info->bits_per_sample, (unsigned)info->data_bytes);
    return ESP_OK;
}

esp_err_t configure_mcp(const McpConfig &cfg)
{
    if (!is_valid_external_gpio(cfg.dac_spi.sclk) || !is_valid_external_gpio(cfg.dac_spi.mosi) || (cfg.dac_spi.miso >= 0 && !is_valid_external_gpio(cfg.dac_spi.miso))) return ESP_ERR_INVALID_ARG;
    if (!is_valid_external_gpio(cfg.adc_spi.sclk) || !is_valid_external_gpio(cfg.adc_spi.mosi) || !is_valid_external_gpio(cfg.adc_spi.miso)) return ESP_ERR_INVALID_ARG;
    if (!valid_cs_array(cfg.dac_cs, cfg.dac_count, MAX_MCP4922_DEVICES) || !valid_cs_array(cfg.adc_cs, cfg.adc_count, MAX_MCP3202_DEVICES)) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < cfg.dac_count; ++i) if (!validate_wiring_gpio_set(cfg.dac_wiring[i]) || !wiring_matches_spi(cfg.dac_wiring[i], cfg.dac_spi)) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < cfg.adc_count; ++i) if (!validate_wiring_gpio_set(cfg.adc_wiring[i]) || !wiring_matches_spi(cfg.adc_wiring[i], cfg.adc_spi)) return ESP_ERR_INVALID_ARG;
    if (!validate_gpio_array_unique(cfg)) return ESP_ERR_INVALID_STATE;
    s_cfg = cfg;
    rebuild_spi_from_wiring(s_cfg);
    if (s_cfg.sample_rate == 0) s_cfg.sample_rate = DEFAULT_RATE;
    if (s_cfg.buffer_frames == 0) s_cfg.buffer_frames = app_audio_buffers::DEFAULT_CAPACITY_FRAMES;
    s_configured = true;
    register_ports_for_config();
    ESP_LOGI(TAG, "Configured MCP audio IO: dac=%u adc=%u rate=%u", static_cast<unsigned>(s_cfg.dac_count), static_cast<unsigned>(s_cfg.adc_count), static_cast<unsigned>(s_cfg.sample_rate));
    return ESP_OK;
}

void register_ports_for_config()
{
    if (!s_configured) return;
    char name[32];
    for (size_t i = 0; i < s_cfg.adc_count; ++i) for (int ch = 0; ch < 2; ++ch) {
        snprintf(name, sizeof(name), "adc%u.ch%d", static_cast<unsigned>(i), ch);
        app_audio_graph::register_port(name, app_audio_graph::PortDirection::SOURCE);
        app_audio_graph::set_port_enabled(name, s_running);
        app_audio_buffers::BusHandle bus;
        app_audio_buffers::create_bus(name, app_audio_buffers::Format{.sample_rate = s_cfg.sample_rate, .channels = 1}, s_cfg.buffer_frames, &bus);
    }
    for (size_t i = 0; i < s_cfg.dac_count; ++i) for (int ch = 0; ch < 2; ++ch) {
        snprintf(name, sizeof(name), "dac%u.ch%d", static_cast<unsigned>(i), ch);
        app_audio_graph::register_port(name, app_audio_graph::PortDirection::SINK);
        app_audio_graph::set_port_enabled(name, s_running);
        app_audio_buffers::BusHandle bus;
        app_audio_buffers::create_bus(name, app_audio_buffers::Format{.sample_rate = s_cfg.sample_rate, .channels = 1}, s_cfg.buffer_frames, &bus);
    }
    ensure_signal_buses();
}

esp_err_t start()
{
    if (!s_configured) return ESP_ERR_INVALID_STATE;
    ESP_RETURN_ON_ERROR(init_spi(), TAG, "SPI init failed");
    s_running = true;
    register_ports_for_config();
    return ESP_OK;
}

esp_err_t stop()
{
    adc_stop();
    dac_stop();
    s_running = false;
    register_ports_for_config();
    return ESP_OK;
}

esp_err_t adc_start()
{
    ESP_RETURN_ON_ERROR(start(), TAG, "io start failed");
    if (s_adc_task_run) return ESP_OK;
    s_adc_task_run = true;
    return xTaskCreate(adc_task, "audio_adc", 4096, nullptr, 8, &s_adc_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t adc_stop()
{
    s_adc_task_run = false;
    return ESP_OK;
}

esp_err_t dac_start()
{
    ESP_RETURN_ON_ERROR(start(), TAG, "io start failed");
    if (s_dac_task_run) return ESP_OK;
    s_dac_task_run = true;
    return xTaskCreate(dac_task, "audio_dac", 4096, nullptr, 8, &s_dac_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t dac_stop()
{
    s_dac_task_run = false;
    return ESP_OK;
}

esp_err_t attach_route(const char *source, const char *sink)
{
    size_t dac; uint8_t ch;
    if (!parse_dac_sink(sink, &dac, &ch)) return ESP_ERR_NOT_SUPPORTED;
    app_audio_buffers::BusHandle bus = app_audio_buffers::find_bus(source);
    if (bus < 0) return ESP_ERR_NOT_FOUND;
    for (auto &in : s_mixer_inputs) {
        if (in.used && strcmp(in.source, source) == 0 && strcmp(in.sink, sink) == 0) return ESP_OK;
    }
    for (auto &in : s_mixer_inputs) {
        if (!in.used) {
            in.used = true;
            strlcpy(in.source, source, sizeof(in.source));
            strlcpy(in.sink, sink, sizeof(in.sink));
            in.dac = dac;
            in.ch = ch;
            return app_audio_buffers::create_tap(bus, sink, &in.tap);
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t detach_route(const char *source, const char *sink)
{
    for (auto &in : s_mixer_inputs) {
        if (in.used && strcmp(in.source, source) == 0 && strcmp(in.sink, sink) == 0) {
            in.used = false;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

IoStatus status()
{
    return IoStatus{.configured = s_configured, .running = s_running, .custom_persisted_loaded = s_custom_persisted_loaded, .dac_count = s_cfg.dac_count, .adc_count = s_cfg.adc_count, .sample_rate = s_cfg.sample_rate};
}

esp_err_t dac_write(size_t dac_index, uint8_t channel, uint16_t value12)
{
    if (!s_running || dac_index >= s_cfg.dac_count || channel > 1 || !s_dac_dev[dac_index]) return ESP_ERR_INVALID_ARG;
    value12 &= 0x0FFF;
    uint16_t word = static_cast<uint16_t>((channel ? 0x8000 : 0x0000) | 0x3000 | value12);
    uint8_t tx[2] = {static_cast<uint8_t>(word >> 8), static_cast<uint8_t>(word & 0xFF)};
    spi_transaction_t t = {};
    t.length = 16;
    t.tx_buffer = tx;
    return spi_device_transmit(s_dac_dev[dac_index], &t);
}

esp_err_t adc_read(size_t adc_index, uint8_t channel, uint16_t *value12)
{
    if (!s_running || adc_index >= s_cfg.adc_count || channel > 1 || !value12 || !s_adc_dev[adc_index]) {
        s_last_adc_error_code = static_cast<uint16_t>(ESP_ERR_INVALID_ARG & 0xffff);
        s_last_adc_error_index = adc_index;
        s_last_adc_error_channel = channel;
        s_last_adc_error_value = value12 ? *value12 : 0;
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t tx[3] = {};
    uint8_t rx[3] = {};
    uint16_t mask = 0x0FFF;
    if (s_cfg.adc_driver[adc_index] == AdcDriver::MCP3002) {
        // MCP3002, 10-bit. First byte: leading 0, Start=1, SGL=1, ODD=channel, MSBF=1, then don't-care bits.
        tx[0] = static_cast<uint8_t>(0x68 | ((channel & 1) << 4));
        tx[1] = 0x00;
        tx[2] = 0x00;
        mask = 0x03FF;
    } else {
        // MCP3202, 12-bit, existing 3-byte alignment.
        tx[0] = static_cast<uint8_t>(0x06 | (channel & 1));
        tx[1] = static_cast<uint8_t>((channel & 1) << 7);
        tx[2] = 0x00;
    }
    spi_transaction_t t = {};
    t.length = 24;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    esp_err_t err = spi_device_transmit(s_adc_dev[adc_index], &t);
    if (err != ESP_OK) {
        s_last_adc_error_code = static_cast<uint16_t>(err & 0xffff);
        s_last_adc_error_index = adc_index;
        s_last_adc_error_channel = channel;
        s_last_adc_error_value = 0;
        return err;
    }
    uint16_t code = static_cast<uint16_t>(((rx[1] & 0x0F) << 8) | rx[2]);
    if (s_cfg.adc_driver[adc_index] == AdcDriver::MCP3002) code = static_cast<uint16_t>(((rx[0] & 0x03) << 8) | rx[1]);
    *value12 = static_cast<uint16_t>(code & mask);
    s_last_adc_ok_value = *value12;
    if (*value12 < s_adc_min_value) s_adc_min_value = *value12;
    if (*value12 > s_adc_max_value) s_adc_max_value = *value12;
    return ESP_OK;
}

IoReadResult adc_read_debug(size_t adc_index, uint8_t channel)
{
    IoReadResult r{.err = ESP_FAIL, .value = 0};
    uint16_t value = 0;
    esp_err_t err = adc_read(adc_index, channel, &value);
    r.err = err;
    r.value = value;
    return r;
}

AdcDebugInfo adc_debug_info()
{
    return AdcDebugInfo{
        .last_error = static_cast<esp_err_t>(s_last_adc_error_code),
        .last_error_index = s_last_adc_error_index,
        .last_error_channel = s_last_adc_error_channel,
        .last_error_value = s_last_adc_error_value,
        .last_ok_value = s_last_adc_ok_value,
        .min_value = s_adc_min_value,
        .max_value = s_adc_max_value,
    };
}

esp_err_t generate_tone(size_t dac_index, uint8_t channel, uint32_t freq_hz, uint32_t duration_ms, uint16_t amplitude)
{
    if (freq_hz == 0) return ESP_ERR_INVALID_ARG;
    ESP_RETURN_ON_ERROR(start(), TAG, "audio io start failed");
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    int64_t next = esp_timer_get_time();
    for (uint32_t n = 0; n < samples; ++n) {
        double v = sin((2.0 * PI * static_cast<double>(freq_hz) * static_cast<double>(n)) / static_cast<double>(rate));
        uint16_t out = static_cast<uint16_t>(2048 + static_cast<int>(v * amplitude));
        dac_write(dac_index, channel, out);
        next += 1000000LL / rate;
        int64_t delay = next - esp_timer_get_time();
        if (delay > 0) esp_rom_delay_us(static_cast<uint32_t>(delay));
    }
    dac_write(dac_index, channel, 2048);
    return ESP_OK;
}

static bool dtmf_freqs(char digit, uint32_t *low, uint32_t *high)
{
    const char *keys = "123A456B789C*0#D";
    const uint32_t lows[4] = {697, 770, 852, 941};
    const uint32_t highs[4] = {1209, 1336, 1477, 1633};
    const char *p = strchr(keys, digit);
    if (!p) return false;
    int idx = static_cast<int>(p - keys);
    *low = lows[idx / 4];
    *high = highs[idx % 4];
    return true;
}

esp_err_t dial_dtmf(size_t dac_index, const char *digits, uint32_t offhook_wait_ms, uint32_t tone_ms, uint32_t pause_ms, bool direct)
{
    if (!digits) return ESP_ERR_INVALID_ARG;
    ESP_RETURN_ON_ERROR(ch1817_set_offhook(true), TAG, "offhook failed");
    vTaskDelay(pdMS_TO_TICKS(offhook_wait_ms));
    for (const char *p = digits; *p; ++p) {
        if (*p == ',' || *p == ' ') { vTaskDelay(pdMS_TO_TICKS(pause_ms)); continue; }
        ESP_RETURN_ON_ERROR(direct ? generate_dtmf(dac_index, *p, tone_ms) : generate_dtmf_source(*p, tone_ms), TAG, "dtmf digit failed");
        vTaskDelay(pdMS_TO_TICKS(pause_ms));
    }
    return ESP_OK;
}

esp_err_t generate_dtmf(size_t dac_index, char digit, uint32_t duration_ms, uint16_t amplitude)
{
    uint32_t f1, f2;
    if (!dtmf_freqs(digit, &f1, &f2)) return ESP_ERR_INVALID_ARG;
    ESP_RETURN_ON_ERROR(start(), TAG, "audio io start failed");
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    int64_t next = esp_timer_get_time();
    for (uint32_t n = 0; n < samples; ++n) {
        double a = sin((2.0 * PI * f1 * n) / rate);
        double b = sin((2.0 * PI * f2 * n) / rate);
        uint16_t out = static_cast<uint16_t>(2048 + static_cast<int>(((a + b) * 0.5) * amplitude));
        dac_write(dac_index, 0, out);
        dac_write(dac_index, 1, out);
        next += 1000000LL / rate;
        int64_t delay = next - esp_timer_get_time();
        if (delay > 0) esp_rom_delay_us(static_cast<uint32_t>(delay));
    }
    dac_write(dac_index, 0, 2048);
    dac_write(dac_index, 1, 2048);
    return ESP_OK;
}

esp_err_t generate_tone_source(uint32_t freq_hz, uint32_t duration_ms, uint16_t amplitude)
{
    if (freq_hz == 0) return ESP_ERR_INVALID_ARG;
    if (!s_configured) return ESP_ERR_INVALID_STATE;
    ensure_signal_buses();
    app_audio_buffers::BusHandle bus = app_audio_buffers::find_bus("tone.source");
    if (bus < 0) return ESP_ERR_NOT_FOUND;
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    for (uint32_t n = 0; n < samples; ++n) {
        double v = sin((2.0 * PI * static_cast<double>(freq_hz) * static_cast<double>(n)) / static_cast<double>(rate));
        app_audio_buffers::sample_t out = static_cast<app_audio_buffers::sample_t>(v * (amplitude << 4));
        app_audio_buffers::write(bus, &out, 1);
    }
    return ESP_OK;
}

esp_err_t generate_dtmf_source(char digit, uint32_t duration_ms, uint16_t amplitude)
{
    uint32_t f1, f2;
    if (!dtmf_freqs(digit, &f1, &f2)) return ESP_ERR_INVALID_ARG;
    if (!s_configured) return ESP_ERR_INVALID_STATE;
    ensure_signal_buses();
    app_audio_buffers::BusHandle bus = app_audio_buffers::find_bus("dtmf.source");
    if (bus < 0) return ESP_ERR_NOT_FOUND;
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    for (uint32_t n = 0; n < samples; ++n) {
        double a = sin((2.0 * PI * f1 * n) / rate);
        double b = sin((2.0 * PI * f2 * n) / rate);
        app_audio_buffers::sample_t out = static_cast<app_audio_buffers::sample_t>(((a + b) * 0.5) * (amplitude << 4));
        app_audio_buffers::write(bus, &out, 1);
    }
    return ESP_OK;
}

static void write_le16(FILE *f, uint16_t v) { fputc(v & 0xff, f); fputc(v >> 8, f); }
static void write_le32(FILE *f, uint32_t v) { write_le16(f, v & 0xffff); write_le16(f, v >> 16); }

static bool commit_temp_recording_file(const char *final_path, std::string &tmp_path)
{
    if (!final_path) return false;
    tmp_path = std::string(final_path) + ".recording";
    unlink(tmp_path.c_str());
    unlink(final_path);
    return true;
}

esp_err_t record_wav_bus(const char *path, const char *source_bus, uint32_t duration_ms)
{
    if (!path || !source_bus) return ESP_ERR_INVALID_ARG;
    app_audio_buffers::BusHandle bus = app_audio_buffers::find_bus(source_bus);
    if (bus < 0) return ESP_ERR_NOT_FOUND;
    app_audio_buffers::TapHandle tap;
    ESP_RETURN_ON_ERROR(app_audio_buffers::create_tap(bus, "record-wav", &tap), TAG, "create record tap failed");
    bool adc_was_running = s_adc_task_run;
    ESP_RETURN_ON_ERROR(adc_start(), TAG, "audio adc start failed");
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    std::string tmp_path;
    if (!commit_temp_recording_file(path, tmp_path)) return ESP_FAIL;
    FILE *f = fopen(tmp_path.c_str(), "wb");
    if (!f) return ESP_FAIL;
    uint32_t data_bytes = samples * sizeof(int16_t);
    fwrite("RIFF", 1, 4, f); write_le32(f, 36 + data_bytes); fwrite("WAVEfmt ", 1, 8, f);
    write_le32(f, 16); write_le16(f, 1); write_le16(f, 1); write_le32(f, rate); write_le32(f, rate * 2); write_le16(f, 2); write_le16(f, 16);
    fwrite("data", 1, 4, f); write_le32(f, data_bytes);
    static constexpr uint16_t SILENCE_THRESHOLD = 12;
    static constexpr uint32_t YIELD_SAMPLES = 64;
    uint32_t silent_samples = 0;
    for (uint32_t i = 0; i < samples; ++i) {
        app_audio_buffers::sample_t pcm = 0;
        size_t got = 0;
        esp_err_t read_err = app_audio_buffers::read(tap, &pcm, 1, &got);
        if (read_err != ESP_OK || got == 0) {
            pcm = 0;
        }
        if (pcm >= -static_cast<int16_t>(SILENCE_THRESHOLD) && pcm <= static_cast<int16_t>(SILENCE_THRESHOLD)) {
            ++silent_samples;
        }
        write_le16(f, static_cast<uint16_t>(pcm));
        if (((i + 1) % YIELD_SAMPLES) == 0) {
            vTaskDelay(pdMS_TO_TICKS((1000ULL * YIELD_SAMPLES) / rate));
        }
    }
    fclose(f);
    if (rename(tmp_path.c_str(), path) != 0) {
        unlink(tmp_path.c_str());
        if (!adc_was_running) adc_stop();
        return ESP_FAIL;
    }
    if (!adc_was_running) adc_stop();
    ESP_LOGI(TAG, "record_wav_bus complete path=%s silent_samples=%u/%u threshold=%u", path, static_cast<unsigned>(silent_samples), static_cast<unsigned>(samples), static_cast<unsigned>(SILENCE_THRESHOLD));
    return ESP_OK;
}

esp_err_t record_wav(const char *path, size_t adc_index, uint8_t channel, uint32_t duration_ms)
{
    if (!path) return ESP_ERR_INVALID_ARG;
    if (s_adc_task_run) {
        ESP_LOGI(TAG, "record_wav stopping background adc task for direct capture");
        adc_stop();
        for (int i = 0; i < 20 && s_adc_task != nullptr; ++i) {
            vTaskDelay(1);
        }
    }
    ESP_LOGI(TAG, "record_wav begin path=%s adc=%u ch=%u duration_ms=%u", path, static_cast<unsigned>(adc_index), static_cast<unsigned>(channel), static_cast<unsigned>(duration_ms));
    ESP_RETURN_ON_ERROR(start(), TAG, "audio io start failed");
    ESP_LOGI(TAG, "record_wav io started");
    uint32_t rate = s_cfg.sample_rate ? s_cfg.sample_rate : DEFAULT_RATE;
    uint32_t samples = (duration_ms * rate) / 1000;
    std::string tmp_path;
    if (!commit_temp_recording_file(path, tmp_path)) return ESP_FAIL;
    FILE *f = fopen(tmp_path.c_str(), "wb");
    if (!f) return ESP_FAIL;
    ESP_LOGI(TAG, "record_wav file opened samples=%u rate=%u", static_cast<unsigned>(samples), static_cast<unsigned>(rate));
    uint32_t data_bytes = samples * sizeof(int16_t);
    fwrite("RIFF", 1, 4, f); write_le32(f, 36 + data_bytes); fwrite("WAVEfmt ", 1, 8, f);
    write_le32(f, 16); write_le16(f, 1); write_le16(f, 1); write_le32(f, rate); write_le32(f, rate * 2); write_le16(f, 2); write_le16(f, 16);
    fwrite("data", 1, 4, f); write_le32(f, data_bytes);
    static constexpr uint16_t SILENCE_THRESHOLD = 12;
    static constexpr uint32_t YIELD_SAMPLES = 64;
    uint32_t silent_samples = 0;
    for (uint32_t i = 0; i < samples; ++i) {
        if (i == 0 || (i % 512) == 0) {
            ESP_LOGI(TAG, "record_wav progress sample=%u/%u", static_cast<unsigned>(i), static_cast<unsigned>(samples));
        }
        uint16_t raw = 2048;
        esp_err_t adc_err = adc_read(adc_index, channel, &raw);
        if (adc_err != ESP_OK) {
            ESP_LOGW(TAG, "record_wav adc_read failed adc=%u ch=%u err=%s", static_cast<unsigned>(adc_index), static_cast<unsigned>(channel), esp_err_to_name(adc_err));
        }
        if (raw >= static_cast<uint16_t>(2048 - SILENCE_THRESHOLD) && raw <= static_cast<uint16_t>(2048 + SILENCE_THRESHOLD)) {
            ++silent_samples;
        }
        int16_t pcm = static_cast<int16_t>((static_cast<int>(raw) - 2048) << 4);
        write_le16(f, static_cast<uint16_t>(pcm));
        if (((i + 1) % YIELD_SAMPLES) == 0) {
            vTaskDelay(pdMS_TO_TICKS((1000ULL * YIELD_SAMPLES) / rate));
        }
    }
    fclose(f);
    if (rename(tmp_path.c_str(), path) != 0) {
        unlink(tmp_path.c_str());
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "record_wav complete path=%s silent_samples=%u/%u threshold=%u", path, static_cast<unsigned>(silent_samples), static_cast<unsigned>(samples), static_cast<unsigned>(SILENCE_THRESHOLD));
    return ESP_OK;
}

} // namespace app_audio_io
