#include "app_commands.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <vector>

#include "app_audio.hpp"
#include "app_audio_dsp.hpp"
#include "app_audio_graph.hpp"
#include "app_audio_io.hpp"
#include "app_fs.hpp"
#include "app_modules.hpp"
#include "app_net.hpp"
#include "app_services.hpp"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "lwip/dns.h"
#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "ping/ping_sock.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace app_commands {

static std::string s_cwd = app_fs::BASE_PATH;

struct SelfTestResult {
    bool valid;
    esp_err_t err;
    char name[32];
    char detail[256];
};

static SelfTestResult s_selftest_results[8] = {};

static void selftest_store(const char *name, esp_err_t err, const char *detail)
{
    for (auto &slot : s_selftest_results) {
        if (slot.valid && strcmp(slot.name, name) == 0) {
            slot.err = err;
            strlcpy(slot.detail, detail ? detail : "", sizeof(slot.detail));
            return;
        }
    }
    for (auto &slot : s_selftest_results) {
        if (!slot.valid) {
            slot.valid = true;
            slot.err = err;
            strlcpy(slot.name, name, sizeof(slot.name));
            strlcpy(slot.detail, detail ? detail : "", sizeof(slot.detail));
            return;
        }
    }
}

static int run_named_selftest(const char *name, Output &out)
{
    char buf[512] = {};
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (strcmp(name, "services") == 0) {
        app_services::ServiceInfo infos[32];
        size_t count = app_services::list(infos, 32);
        size_t running = 0;
        size_t enabled = 0;
        for (size_t i = 0; i < count && i < 32; ++i) {
            if (infos[i].enabled) ++enabled;
            if (infos[i].state == app_services::State::RUNNING) ++running;
        }
        snprintf(buf, sizeof(buf), "validation=pass\nregistered_services=%u\nenabled_services=%u\nrunning_services=%u\n", (unsigned)count, (unsigned)enabled, (unsigned)running);
        err = ESP_OK;
    } else if (strcmp(name, "audio.io") == 0) {
        err = app_audio_io::audio_io_validate_text(buf, sizeof(buf));
    } else if (strcmp(name, "mcp3202") == 0) {
        err = app_audio_io::mcp3202_validate_text(0, buf, sizeof(buf));
    } else if (strcmp(name, "graph") == 0) {
        err = app_audio_graph::validate(buf, sizeof(buf));
    } else if (strcmp(name, "dsp") == 0) {
        err = app_audio_dsp::validate(buf, sizeof(buf));
    } else if (strcmp(name, "modules") == 0) {
        err = app_modules::validate(buf, sizeof(buf));
    }
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return 0;
    }
    selftest_store(name, err, buf);
    if (err != ESP_OK) {
        out.printf("selftest %s failed: %s\n%s", name, esp_err_to_name(err), buf);
        return 1;
    }
    out.printf("selftest %s passed\n%s", name, buf);
    return 0;
}

enum class GpioUiMode : uint8_t {
    Unknown = 0,
    Floating,
    Input,
    Output,
};

struct GpioUiState {
    GpioUiMode mode;
    int value;
};

static GpioUiState s_gpio_state[64] = {};

static const char *gpio_ui_mode_name(GpioUiMode mode)
{
    switch (mode) {
    case GpioUiMode::Floating: return "floating";
    case GpioUiMode::Input: return "in";
    case GpioUiMode::Output: return "out";
    default: return "unknown";
    }
}

static bool gpio_parse_mode(const char *s, GpioUiMode &mode)
{
    if (!s) return false;
    if (strcmp(s, "floating") == 0 || strcmp(s, "float") == 0 || strcmp(s, "z") == 0 || strcmp(s, "~") == 0) { mode = GpioUiMode::Floating; return true; }
    if (strcmp(s, "in") == 0 || strcmp(s, "input") == 0) { mode = GpioUiMode::Input; return true; }
    if (strcmp(s, "out") == 0 || strcmp(s, "output") == 0) { mode = GpioUiMode::Output; return true; }
    return false;
}

static bool gpio_index_ok(int gpio)
{
    return gpio >= 0 && gpio < static_cast<int>(sizeof(s_gpio_state) / sizeof(s_gpio_state[0]));
}

static bool gpio_validate(Output &out, int gpio, bool writable)
{
    if (!app_audio_io::is_valid_external_gpio(gpio) || !gpio_index_ok(gpio)) {
        out.write("invalid/reserved gpio\n");
        return false;
    }
    if (writable && app_audio_io::is_service_gpio(gpio)) {
        out.printf("GPIO%d is reserved for a service. Use dedicated commands.\n", gpio);
        return false;
    }
    return true;
}

static void gpio_print_state(Output &out, int gpio)
{
    GpioUiState &st = s_gpio_state[gpio];
    if (st.mode == GpioUiMode::Unknown) {
        st.value = gpio_get_level(static_cast<gpio_num_t>(gpio));
        out.printf("GPIO%d mode=unknown value=%d\n", gpio, st.value);
        return;
    }
    if (st.mode == GpioUiMode::Floating) {
        out.printf("GPIO%d mode=floating value=Z\n", gpio);
        return;
    }
    st.value = gpio_get_level(static_cast<gpio_num_t>(gpio));
    out.printf("GPIO%d mode=%s value=%d\n", gpio, gpio_ui_mode_name(st.mode), st.value);
}

void Output::printf(const char *fmt, ...)
{
    char stack_buf[256];
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(stack_buf, sizeof(stack_buf), fmt, args);
    va_end(args);
    if (len < 0) {
        return;
    }
    if (static_cast<size_t>(len) < sizeof(stack_buf)) {
        write(stack_buf);
        return;
    }
    std::string heap_buf(static_cast<size_t>(len) + 1, '\0');
    va_start(args, fmt);
    vsnprintf(heap_buf.data(), heap_buf.size(), fmt, args);
    va_end(args);
    write(heap_buf.c_str());
}

void StringOutput::write(const char *s)
{
    if (s) {
        buffer_ += s;
    }
}

const std::string &StringOutput::str() const
{
    return buffer_;
}

void StdoutOutput::write(const char *s)
{
    fputs(s ? s : "", stdout);
}

struct PingContext {
    SemaphoreHandle_t done;
    Output *out;
    uint32_t transmitted;
    uint32_t received;
};

static void ping_success_cb(esp_ping_handle_t hdl, void *args)
{
    auto *ctx = static_cast<PingContext *>(args);
    uint8_t ttl = 0;
    uint16_t seqno = 0;
    uint32_t elapsed = 0;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
    ctx->received++;
    ctx->out->printf("reply from seq=%u ttl=%u time=%ums\n", seqno, ttl, elapsed);
}

static void ping_timeout_cb(esp_ping_handle_t hdl, void *args)
{
    (void)hdl;
    auto *ctx = static_cast<PingContext *>(args);
    ctx->out->printf("request timeout\n");
}

static void ping_end_cb(esp_ping_handle_t hdl, void *args)
{
    (void)hdl;
    auto *ctx = static_cast<PingContext *>(args);
    xSemaphoreGive(ctx->done);
}

static bool parse_int(const char *s, int &value)
{
    if (!s || !s[0]) return false;
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (!end || *end != '\0') return false;
    value = static_cast<int>(v);
    return true;
}

static int cmd_ping(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: ping <host> [count]\n");
        return 1;
    }

    ip_addr_t target_addr = {};
    err_t dns_err = dns_gethostbyname(argv[1], &target_addr, nullptr, nullptr);
    if (dns_err != ERR_OK) {
        out.printf("ping: failed to resolve host: %s\n", argv[1]);
        return 1;
    }

    uint32_t count = argc > 2 ? static_cast<uint32_t>(strtoul(argv[2], nullptr, 10)) : 4;
    if (count == 0) count = 4;

    PingContext ctx = {
        .done = xSemaphoreCreateBinary(),
        .out = &out,
        .transmitted = count,
        .received = 0,
    };
    if (!ctx.done) {
        out.write("ping: failed to allocate semaphore\n");
        return 1;
    }

    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    config.target_addr = target_addr;
    config.count = count;
    config.interval_ms = 1000;
    config.task_stack_size = 3072;

    esp_ping_callbacks_t cbs = {};
    cbs.on_ping_success = ping_success_cb;
    cbs.on_ping_timeout = ping_timeout_cb;
    cbs.on_ping_end = ping_end_cb;
    cbs.cb_args = &ctx;

    esp_ping_handle_t handle = nullptr;
    esp_err_t err = esp_ping_new_session(&config, &cbs, &handle);
    if (err != ESP_OK || !handle) {
        vSemaphoreDelete(ctx.done);
        out.printf("ping: failed to start: %s\n", esp_err_to_name(err));
        return 1;
    }

    err = esp_ping_start(handle);
    if (err == ESP_OK) {
        xSemaphoreTake(ctx.done, pdMS_TO_TICKS((count * 1500U) + 2000U));
        out.printf("ping summary: tx=%u rx=%u\n", static_cast<unsigned>(ctx.transmitted), static_cast<unsigned>(ctx.received));
    } else {
        out.printf("ping: start failed: %s\n", esp_err_to_name(err));
    }

    esp_ping_delete_session(handle);
    vSemaphoreDelete(ctx.done);
    return err == ESP_OK ? 0 : 1;
}

static int cmd_ip(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    auto net = app_net::get_status();
    out.printf("link=%s ip=%s gw=%s netmask=%s\n", net.link_up ? "up" : "down", net.ip, net.gateway, net.netmask);
    return 0;
}

static int cmd_reboot(Output &out, int argc, char **argv)
{
    (void)out; (void)argc; (void)argv;
    esp_restart();
    return 0;
}

static int cmd_pwd(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    out.printf("%s\n", s_cwd.c_str());
    return 0;
}

static int cmd_cd(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        s_cwd = app_fs::BASE_PATH;
        return 0;
    }
    s_cwd = app_fs::normalize_path(argv[1], s_cwd.c_str());
    out.printf("%s\n", s_cwd.c_str());
    return 0;
}

static int cmd_ls(Output &out, int argc, char **argv)
{
    std::string path = app_fs::normalize_path(argc > 1 ? argv[1] : ".", s_cwd.c_str());
    std::vector<app_fs::Entry> entries;
    esp_err_t err = app_fs::list_dir(path.c_str(), entries);
    if (err != ESP_OK) {
        out.printf("ls: %s: %s\n", app_fs::display_path(path), esp_err_to_name(err));
        return 1;
    }
    for (const auto &entry : entries) {
        out.printf("%s %8u %s\n", entry.is_dir ? "d" : "-", static_cast<unsigned>(entry.size), entry.name.c_str());
    }
    return 0;
}

static int cmd_cat(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: cat <file>\n");
        return 1;
    }
    std::string path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    std::string content;
    bool truncated = false;
    esp_err_t err = app_fs::read_text_file(path.c_str(), 8192, content, truncated);
    if (err != ESP_OK) {
        out.printf("cat: %s: %s\n", app_fs::display_path(path), esp_err_to_name(err));
        return 1;
    }
    out.write(content.c_str());
    if (truncated) out.write("\n[truncated]\n");
    return 0;
}

static int cmd_rm(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: rm <file>\n");
        return 1;
    }
    std::string path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    esp_err_t err = app_fs::remove_path(path.c_str(), false);
    if (err != ESP_OK) {
        out.printf("rm: %s: %s\n", app_fs::display_path(path), esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int cmd_mv(Output &out, int argc, char **argv)
{
    if (argc < 3) {
        out.write("usage: mv <old> <new>\n");
        return 1;
    }
    std::string old_path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    std::string new_path = app_fs::normalize_path(argv[2], s_cwd.c_str());
    esp_err_t err = app_fs::rename_path(old_path.c_str(), new_path.c_str(), true);
    if (err != ESP_OK) {
        out.printf("mv: %s -> %s: %s\n", app_fs::display_path(old_path), app_fs::display_path(new_path), esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int cmd_cp(Output &out, int argc, char **argv)
{
    if (argc < 3) {
        out.write("usage: cp <src> <dst>\n");
        return 1;
    }
    std::string src_path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    std::string dst_path = app_fs::normalize_path(argv[2], s_cwd.c_str());
    esp_err_t err = app_fs::copy_file(src_path.c_str(), dst_path.c_str(), true);
    if (err != ESP_OK) {
        out.printf("cp: %s -> %s: %s\n", app_fs::display_path(src_path), app_fs::display_path(dst_path), esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int cmd_mkdir(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: mkdir <dir>\n");
        return 1;
    }
    std::string path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    esp_err_t err = app_fs::mkdir_path(path.c_str());
    if (err != ESP_OK) {
        out.printf("mkdir: %s: %s\n", app_fs::display_path(path), esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int cmd_rmdir(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: rmdir <dir>\n");
        return 1;
    }
    std::string path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    esp_err_t err = app_fs::remove_path(path.c_str(), false);
    if (err != ESP_OK) {
        out.printf("rmdir: %s: %s\n", app_fs::display_path(path), esp_err_to_name(err));
        return 1;
    }
    return 0;
}

enum class WizardDevice : uint8_t {
    None = 0,
    Dac,
    Adc,
};

enum class WizardStep : uint8_t {
    Idle = 0,
    DacCs,
    DacSck,
    DacSdi,
    DacLdacTied,
    DacLdacGpio,
    DacShdnTied,
    DacShdnGpio,
    DacVrefA,
    DacVrefB,
    DacCh1817,
    DacClock,
    DacConfirm,
    AdcCs,
    AdcClk,
    AdcDi,
    AdcDo,
    AdcVref,
    AdcCh1817,
    AdcCh0,
    AdcCh1,
    AdcClock,
    AdcProtocolFeedback,
    AdcVerification,
    AdcConfirm,
};

struct WizardState {
    bool active;
    WizardDevice device;
    WizardStep step;
    app_audio_io::McpConfig cfg;
    app_audio_io::Mcp4922Wiring dac;
    app_audio_io::Mcp3202Wiring adc;
    bool dac_ldac_tied_gnd;
    bool dac_shdn_tied_3v3;
    bool dac_vrefa_3v3;
    bool dac_vrefb_3v3;
    bool dac_ch1817_xmit;
    bool adc_vref_3v3;
    bool adc_ch1817_rcv;
    uint32_t dac_spi_hz;
    uint32_t adc_spi_hz;
};

static WizardState s_wizard = {
    .active = false,
    .device = WizardDevice::None,
    .step = WizardStep::Idle,
    .cfg = {},
    .dac = {},
    .adc = {},
    .dac_ldac_tied_gnd = true,
    .dac_shdn_tied_3v3 = true,
    .dac_vrefa_3v3 = true,
    .dac_vrefb_3v3 = true,
    .dac_ch1817_xmit = false,
    .adc_vref_3v3 = true,
    .adc_ch1817_rcv = false,
    .dac_spi_hz = 20000000,
    .adc_spi_hz = 900000,
};

static void wizard_reset()
{
    s_wizard.active = false;
    s_wizard.device = WizardDevice::None;
    s_wizard.step = WizardStep::Idle;
    s_wizard.cfg = app_audio_io::status().configured ? app_audio_io::current_config() : app_audio::default_mcp_config();
    s_wizard.dac = s_wizard.cfg.dac_wiring[0];
    s_wizard.adc = s_wizard.cfg.adc_wiring[0];
    s_wizard.dac_ldac_tied_gnd = true;
    s_wizard.dac_shdn_tied_3v3 = true;
    s_wizard.dac_vrefa_3v3 = true;
    s_wizard.dac_vrefb_3v3 = true;
    s_wizard.dac_ch1817_xmit = false;
    s_wizard.adc_vref_3v3 = true;
    s_wizard.adc_ch1817_rcv = false;
    s_wizard.dac_spi_hz = 20000000;
    s_wizard.adc_spi_hz = 900000;
}

static const char *wizard_adc_driver_name()
{
    return s_wizard.cfg.adc_driver[0] == app_audio_io::AdcDriver::MCP3002 ? "MCP3002" : "MCP3202";
}

static const char *wizard_step_prompt()
{
    switch (s_wizard.step) {
    case WizardStep::DacCs: return "MCP4922 DAC step 1/10: Enter GPIO for pin 3 CS / chip-select / slave-select.";
    case WizardStep::DacSck: return "MCP4922 DAC step 2/10: Enter GPIO for pin 4 SCK / CLK / clock.";
    case WizardStep::DacSdi: return "MCP4922 DAC step 3/10: Enter GPIO for pin 5 SDI / DIN / data-in from MCU.";
    case WizardStep::DacLdacTied: return "MCP4922 DAC step 4/10: For pin 8 LDAC, is it tied to GND for automatic output updates? Answer yes or no.";
    case WizardStep::DacLdacGpio: return "MCP4922 DAC step 5/10: Enter GPIO for pin 8 LDAC MCU control.";
    case WizardStep::DacShdnTied: return "MCP4922 DAC step 6/10: For pin 9 SHDN, is it tied to +3.3VDC so the DAC stays enabled? Answer yes or no.";
    case WizardStep::DacShdnGpio: return "MCP4922 DAC step 7/10: Enter GPIO for pin 9 SHDN MCU control.";
    case WizardStep::DacVrefA: return "MCP4922 DAC step 8/10: For pin 13 VREFA, is it tied to +3.3VDC? Answer yes or no.";
    case WizardStep::DacVrefB: return "MCP4922 DAC step 9/10: For pin 11 VREFB, is it tied to +3.3VDC? Answer yes or no.";
    case WizardStep::DacCh1817: return "MCP4922 DAC step 10/10: Is pin 14 VOUTA or pin 10 VOUTB wired to the CH1817-LM XMIT input side? Answer yes or no.";
    case WizardStep::DacClock: return "MCP4922 DAC clock: Enter desired SPI clock in Hz. Typical maximum is 20000000.";
    case WizardStep::DacConfirm: return "MCP4922 DAC summary ready. Use 'audio wizard status' to review, then 'audio wizard save' to persist or 'audio wizard cancel' to abort.";
    case WizardStep::AdcCs: return "ADC step 1/10: Enter GPIO for pin 1 CS/SHDN / chip-select / slave-select.";
    case WizardStep::AdcClk: return "ADC step 2/10: Enter GPIO for pin 7 CLK / SCK / clock.";
    case WizardStep::AdcDi: return "ADC step 3/10: Enter GPIO for pin 5 DIN / command-in from MCU.";
    case WizardStep::AdcDo: return "ADC step 4/10: Enter GPIO for pin 6 DOUT / data-out to MCU.";
    case WizardStep::AdcVref: return "ADC step 5/10: For pin 8 VDD/VREF, is it tied to +3.3VDC? Answer yes or no.";
    case WizardStep::AdcCh1817: return "ADC step 6/10: Is pin 2 CH0 or pin 3 CH1 wired to the CH1817-LM RCV output side? Answer yes or no.";
    case WizardStep::AdcCh0: return "ADC step 7/10: Enter GPIO label mapping for pin 2 CH0 if applicable, or -1 to skip.";
    case WizardStep::AdcCh1: return "ADC step 8/10: Enter GPIO label mapping for pin 3 CH1 if applicable, or -1 to skip.";
    case WizardStep::AdcClock: return "ADC step 9/10: Enter desired SPI clock in Hz. MCP3202 conservative 3.3V recommendation is 900000 or less; MCP3002 allows higher clocks but stay conservative.";
    case WizardStep::AdcProtocolFeedback: return "ADC step 10/10: Require protocol feedback from SPI DOUT/MISO? Answer yes or no.";
    case WizardStep::AdcVerification: return "ADC verification level: answer driver-only or spi-read.";
    case WizardStep::AdcConfirm: return "ADC summary ready. Use 'audio wizard status' to review, then 'audio wizard save' to persist or 'audio wizard cancel' to abort.";
    default: return "No active wizard.";
    }
}

static bool parse_yes_no_text(const char *s, bool &value)
{
    if (!s) return false;
    if (strcmp(s, "yes") == 0 || strcmp(s, "y") == 0 || strcmp(s, "1") == 0) { value = true; return true; }
    if (strcmp(s, "no") == 0 || strcmp(s, "n") == 0 || strcmp(s, "0") == 0) { value = false; return true; }
    return false;
}

static bool parse_gpio_or_skip_text(const char *s, int &gpio, bool allow_skip)
{
    if (!s) return false;
    if (allow_skip && (strcmp(s, "-1") == 0 || strcmp(s, "skip") == 0 || strcmp(s, "none") == 0)) {
        gpio = -1;
        return true;
    }
    int value = 0;
    if (!parse_int(s, value) || !app_audio_io::is_valid_external_gpio(value)) return false;
    gpio = value;
    return true;
}

static void wizard_start(WizardDevice device)
{
    wizard_reset();
    s_wizard.active = true;
    s_wizard.device = device;
    s_wizard.step = (device == WizardDevice::Dac) ? WizardStep::DacCs : WizardStep::AdcCs;
}

static int wizard_status(Output &out)
{
    if (!s_wizard.active) {
        out.write("No active audio wizard. Start one with: audio wizard start dac|adc\n");
        return 0;
    }
    out.printf("wizard=%s\nstep=%s\n", s_wizard.device == WizardDevice::Dac ? "mcp4922-dac" : "mcp3202-adc", wizard_step_prompt());
    if (s_wizard.device == WizardDevice::Dac) {
        out.printf("CS=%d SCK=%d SDI=%d LDAC=%d SHDN=%d VREFA=%s VREFB=%s CH1817_XMIT=%s SPI_HZ=%u\n",
                   s_wizard.dac.cs_gpio, s_wizard.dac.sck_gpio, s_wizard.dac.sdi_gpio, s_wizard.dac.ldac_gpio, s_wizard.dac.shdn_gpio,
                   s_wizard.dac_vrefa_3v3 ? "+3.3VDC" : "external/custom",
                   s_wizard.dac_vrefb_3v3 ? "+3.3VDC" : "external/custom",
                   s_wizard.dac_ch1817_xmit ? "yes" : "no",
                   static_cast<unsigned>(s_wizard.dac_spi_hz));
    } else {
        out.printf("driver=%s CS=%d CLK=%d DI=%d DO=%d CH0=%d CH1=%d VREF=%s CH1817_RCV=%s SPI_HZ=%u protocol_feedback_required=%s verification_level=%s\n",
                   wizard_adc_driver_name(), s_wizard.adc.cs_gpio, s_wizard.adc.clk_gpio, s_wizard.adc.di_gpio, s_wizard.adc.do_gpio, s_wizard.adc.ch0_gpio, s_wizard.adc.ch1_gpio,
                   s_wizard.adc_vref_3v3 ? "+3.3VDC" : "external/custom",
                   s_wizard.adc_ch1817_rcv ? "yes" : "no",
                   static_cast<unsigned>(s_wizard.adc_spi_hz),
                   s_wizard.cfg.adc_protocol_feedback_required[0] ? "yes" : "no",
                   s_wizard.cfg.adc_verification_level[0] == app_audio_io::VerificationLevel::SpiRead ? "spi-read" : "driver-only");
    }
    return 0;
}

static int wizard_answer(Output &out, const char *answer)
{
    if (!s_wizard.active || !answer) {
        out.write("No active audio wizard. Start one with: audio wizard start dac|adc\n");
        return 1;
    }

    bool yn = false;
    int gpio = -1;
    uint32_t hz = 0;

    switch (s_wizard.step) {
    case WizardStep::DacCs:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for DAC CS.\n"); return 1; }
        s_wizard.dac.cs_gpio = gpio; s_wizard.step = WizardStep::DacSck; break;
    case WizardStep::DacSck:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for DAC SCK.\n"); return 1; }
        s_wizard.dac.sck_gpio = gpio; s_wizard.step = WizardStep::DacSdi; break;
    case WizardStep::DacSdi:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for DAC SDI.\n"); return 1; }
        s_wizard.dac.sdi_gpio = gpio; s_wizard.step = WizardStep::DacLdacTied; break;
    case WizardStep::DacLdacTied:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for LDAC.\n"); return 1; }
        s_wizard.dac_ldac_tied_gnd = yn; s_wizard.dac.ldac_gpio = yn ? -1 : s_wizard.dac.ldac_gpio; s_wizard.dac.ldac_mcu_controlled = !yn; s_wizard.step = yn ? WizardStep::DacShdnTied : WizardStep::DacLdacGpio; break;
    case WizardStep::DacLdacGpio:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for DAC LDAC.\n"); return 1; }
        s_wizard.dac.ldac_gpio = gpio; s_wizard.step = WizardStep::DacShdnTied; break;
    case WizardStep::DacShdnTied:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for SHDN.\n"); return 1; }
        s_wizard.dac_shdn_tied_3v3 = yn; s_wizard.dac.shdn_gpio = yn ? -1 : s_wizard.dac.shdn_gpio; s_wizard.dac.shdn_mcu_controlled = !yn; s_wizard.step = yn ? WizardStep::DacVrefA : WizardStep::DacShdnGpio; break;
    case WizardStep::DacShdnGpio:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for DAC SHDN.\n"); return 1; }
        s_wizard.dac.shdn_gpio = gpio; s_wizard.step = WizardStep::DacVrefA; break;
    case WizardStep::DacVrefA:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for VREFA.\n"); return 1; }
        s_wizard.dac_vrefa_3v3 = yn; s_wizard.dac.vrefa_gpio = -1; s_wizard.step = WizardStep::DacVrefB; break;
    case WizardStep::DacVrefB:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for VREFB.\n"); return 1; }
        s_wizard.dac_vrefb_3v3 = yn; s_wizard.dac.vrefb_gpio = -1; s_wizard.step = WizardStep::DacCh1817; break;
    case WizardStep::DacCh1817:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for CH1817 XMIT routing.\n"); return 1; }
        s_wizard.dac_ch1817_xmit = yn; s_wizard.step = WizardStep::DacClock; break;
    case WizardStep::DacClock:
        { char *end = nullptr; unsigned long v = strtoul(answer, &end, 10); if (!end || *end != 0) { out.write("Enter DAC SPI clock in Hz.\n"); return 1; } hz = static_cast<uint32_t>(v); s_wizard.dac_spi_hz = hz; if (hz > 20000000U) out.write("Warning: DAC SPI clock exceeds the typical 20 MHz device limit.\n"); s_wizard.step = WizardStep::DacConfirm; }
        break;
    case WizardStep::AdcCs:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for ADC CS.\n"); return 1; }
        s_wizard.adc.cs_gpio = gpio; s_wizard.step = WizardStep::AdcClk; break;
    case WizardStep::AdcClk:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for ADC CLK.\n"); return 1; }
        s_wizard.adc.clk_gpio = gpio; s_wizard.step = WizardStep::AdcDi; break;
    case WizardStep::AdcDi:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for ADC DI.\n"); return 1; }
        s_wizard.adc.di_gpio = gpio; s_wizard.step = WizardStep::AdcDo; break;
    case WizardStep::AdcDo:
        if (!parse_gpio_or_skip_text(answer, gpio, false)) { out.write("Enter a valid GPIO number for ADC DO.\n"); return 1; }
        s_wizard.adc.do_gpio = gpio; s_wizard.step = WizardStep::AdcVref; break;
    case WizardStep::AdcVref:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for ADC VDD/VREF.\n"); return 1; }
        s_wizard.adc_vref_3v3 = yn; s_wizard.adc.vref_gpio = -1; s_wizard.step = WizardStep::AdcCh1817; break;
    case WizardStep::AdcCh1817:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for CH1817 RCV routing.\n"); return 1; }
        s_wizard.adc_ch1817_rcv = yn; s_wizard.step = WizardStep::AdcCh0; break;
    case WizardStep::AdcCh0:
        if (!parse_gpio_or_skip_text(answer, gpio, true)) { out.write("Enter GPIO or -1 for ADC CH0.\n"); return 1; }
        s_wizard.adc.ch0_gpio = gpio; s_wizard.step = WizardStep::AdcCh1; break;
    case WizardStep::AdcCh1:
        if (!parse_gpio_or_skip_text(answer, gpio, true)) { out.write("Enter GPIO or -1 for ADC CH1.\n"); return 1; }
        s_wizard.adc.ch1_gpio = gpio; s_wizard.step = WizardStep::AdcClock; break;
    case WizardStep::AdcClock:
        { char *end = nullptr; unsigned long v = strtoul(answer, &end, 10); if (!end || *end != 0) { out.write("Enter ADC SPI clock in Hz.\n"); return 1; } hz = static_cast<uint32_t>(v); s_wizard.adc_spi_hz = hz; if (hz > 900000U) out.write("Warning: at 3.3VDC this may be an overclock depending on timing margin and source impedance.\n"); s_wizard.step = WizardStep::AdcProtocolFeedback; }
        break;
    case WizardStep::AdcProtocolFeedback:
        if (!parse_yes_no_text(answer, yn)) { out.write("Answer yes or no for ADC protocol feedback.\n"); return 1; }
        s_wizard.cfg.adc_protocol_feedback_required[0] = yn;
        s_wizard.step = WizardStep::AdcVerification;
        break;
    case WizardStep::AdcVerification:
        if (strcmp(answer, "spi-read") == 0 || strcmp(answer, "read") == 0) s_wizard.cfg.adc_verification_level[0] = app_audio_io::VerificationLevel::SpiRead;
        else if (strcmp(answer, "driver-only") == 0 || strcmp(answer, "driver") == 0) s_wizard.cfg.adc_verification_level[0] = app_audio_io::VerificationLevel::DriverOnly;
        else { out.write("Answer driver-only or spi-read.\n"); return 1; }
        s_wizard.step = WizardStep::AdcConfirm;
        break;
    default:
        break;
    }

    out.printf("OK\n%s\n", wizard_step_prompt());
    return 0;
}

static int wizard_save(Output &out)
{
    if (!s_wizard.active) {
        out.write("No active audio wizard.\n");
        return 1;
    }

    if (s_wizard.device == WizardDevice::Dac) {
        if (s_wizard.step != WizardStep::DacConfirm) {
            out.write("DAC wizard is not complete yet. Use 'audio wizard status' to see the next step.\n");
            return 1;
        }
        s_wizard.cfg.dac_wiring[0] = s_wizard.dac;
        s_wizard.cfg.dac_spi = {.sclk = s_wizard.dac.sck_gpio, .mosi = s_wizard.dac.sdi_gpio, .miso = -1};
        s_wizard.cfg.dac_cs[0] = s_wizard.dac.cs_gpio;
        s_wizard.cfg.dac_count = 1;
    } else if (s_wizard.device == WizardDevice::Adc) {
        if (s_wizard.step != WizardStep::AdcConfirm) {
            out.write("ADC wizard is not complete yet. Use 'audio wizard status' to see the next step.\n");
            return 1;
        }
        s_wizard.cfg.adc_wiring[0] = s_wizard.adc;
        s_wizard.cfg.adc_spi = {.sclk = s_wizard.adc.clk_gpio, .mosi = s_wizard.adc.di_gpio, .miso = s_wizard.adc.do_gpio};
        s_wizard.cfg.adc_cs[0] = s_wizard.adc.cs_gpio;
        s_wizard.cfg.adc_count = 1;
    }

    esp_err_t err = app_audio_io::configure_mcp(s_wizard.cfg);
    if (err != ESP_OK) {
        out.printf("Failed to apply audio IO configuration: %s\n", esp_err_to_name(err));
        return 1;
    }
    app_audio_io::save_configs();
    wizard_reset();
    out.write("Loaded custom persisted audio IO config\n");
    return 0;
}

static int cmd_audio_wizard(Output &out, int argc, char **argv)
{
    if (argc < 3) {
        out.write("usage: audio wizard <start dac|start adc|status|answer <value>|save|cancel>\n");
        return 1;
    }

    if (strcmp(argv[2], "start") == 0) {
        if (argc < 4) {
            out.write("usage: audio wizard start <dac|adc>\n");
            return 1;
        }
        if (strcmp(argv[3], "dac") == 0) {
            wizard_start(WizardDevice::Dac);
        } else if (strcmp(argv[3], "adc") == 0) {
            wizard_start(WizardDevice::Adc);
            if (argc >= 5 && strcmp(argv[4], "mcp3002") == 0) s_wizard.cfg.adc_driver[0] = app_audio_io::AdcDriver::MCP3002;
            else s_wizard.cfg.adc_driver[0] = app_audio_io::AdcDriver::MCP3202;
        } else {
            out.write("use 'dac' or 'adc'\n");
            return 1;
        }
        out.printf("Started %s wizard\n%s\n", s_wizard.device == WizardDevice::Dac ? "MCP4922 DAC" : wizard_adc_driver_name(), wizard_step_prompt());
        return 0;
    }

    if (strcmp(argv[2], "status") == 0) {
        return wizard_status(out);
    }

    if (strcmp(argv[2], "answer") == 0) {
        if (argc < 4) {
            out.write("usage: audio wizard answer <value>\n");
            return 1;
        }
        return wizard_answer(out, argv[3]);
    }

    if (strcmp(argv[2], "save") == 0) {
        return wizard_save(out);
    }

    if (strcmp(argv[2], "cancel") == 0) {
        wizard_reset();
        out.write("Audio wizard cancelled.\n");
        return 0;
    }

    out.write("usage: audio wizard <start dac|start adc|status|answer <value>|save|cancel>\n");
    return 1;
}

static int cmd_df(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    auto fs = app_fs::get_status();
    out.printf("Filesystem  Mounted  Used       Total      Use%%\n");
    unsigned pct = fs.total ? static_cast<unsigned>((fs.used * 100) / fs.total) : 0;
    out.printf("littlefs    %s      %u  %u  %u%%\n", fs.mounted ? "yes" : "no ", static_cast<unsigned>(fs.used), static_cast<unsigned>(fs.total), pct);
    return 0;
}

static int cmd_heap(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    out.printf("free heap: %u\n", static_cast<unsigned>(esp_get_free_heap_size()));
    out.printf("min free heap: %u\n", static_cast<unsigned>(esp_get_minimum_free_heap_size()));
    return 0;
}

static int cmd_gpio_mode(Output &out, int argc, char **argv)
{
    if (argc < 3) { out.write("usage: gpio-mode <gpio> <floating|in|out>\n"); return 1; }
    int gpio = atoi(argv[1]);
    GpioUiMode mode = GpioUiMode::Unknown;
    if (!gpio_parse_mode(argv[2], mode)) { out.write("invalid mode; use floating|in|out\n"); return 1; }
    if (!gpio_validate(out, gpio, true)) return 1;

    gpio_reset_pin(static_cast<gpio_num_t>(gpio));
    gpio_set_pull_mode(static_cast<gpio_num_t>(gpio), GPIO_FLOATING);

    if (mode == GpioUiMode::Floating) {
        gpio_set_direction(static_cast<gpio_num_t>(gpio), GPIO_MODE_DISABLE);
        s_gpio_state[gpio].mode = mode;
        s_gpio_state[gpio].value = 0;
    } else if (mode == GpioUiMode::Input) {
        gpio_set_direction(static_cast<gpio_num_t>(gpio), GPIO_MODE_INPUT);
        s_gpio_state[gpio].mode = mode;
        s_gpio_state[gpio].value = gpio_get_level(static_cast<gpio_num_t>(gpio));
    } else if (mode == GpioUiMode::Output) {
        gpio_set_direction(static_cast<gpio_num_t>(gpio), GPIO_MODE_OUTPUT);
        gpio_set_drive_capability(static_cast<gpio_num_t>(gpio), GPIO_DRIVE_CAP_3);
        gpio_set_level(static_cast<gpio_num_t>(gpio), s_gpio_state[gpio].value ? 1 : 0);
        s_gpio_state[gpio].mode = mode;
        s_gpio_state[gpio].value = s_gpio_state[gpio].value ? 1 : 0;
    }

    gpio_print_state(out, gpio);
    return 0;
}

static int cmd_gpio_read(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: gpio-read <gpio>\n"); return 1; }
    int gpio = atoi(argv[1]);
    if (!gpio_validate(out, gpio, false)) return 1;
    int level = gpio_get_level(static_cast<gpio_num_t>(gpio));
    if (gpio_index_ok(gpio)) s_gpio_state[gpio].value = level;
    out.printf("GPIO%d value=%d\n", gpio, level);
    return 0;
}

static int cmd_gpio_write(Output &out, int argc, char **argv)
{
    if (argc < 3) { out.write("usage: gpio-write <gpio> <0|1>\n"); return 1; }
    int gpio = atoi(argv[1]);
    int level = atoi(argv[2]) ? 1 : 0;
    if (!gpio_validate(out, gpio, true)) return 1;
    gpio_reset_pin(static_cast<gpio_num_t>(gpio));
    gpio_set_pull_mode(static_cast<gpio_num_t>(gpio), GPIO_FLOATING);
    gpio_set_direction(static_cast<gpio_num_t>(gpio), GPIO_MODE_OUTPUT);
    gpio_set_drive_capability(static_cast<gpio_num_t>(gpio), GPIO_DRIVE_CAP_3);
    gpio_set_level(static_cast<gpio_num_t>(gpio), level);
    s_gpio_state[gpio].mode = GpioUiMode::Output;
    s_gpio_state[gpio].value = level;
    gpio_print_state(out, gpio);
    return 0;
}

static int cmd_gpio_state(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: gpio-state <gpio>\n"); return 1; }
    int gpio = atoi(argv[1]);
    if (!gpio_validate(out, gpio, false)) return 1;
    gpio_print_state(out, gpio);
    return 0;
}

static int cmd_gpio_list(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    static constexpr int PINS[] = {2,3,4,5,6,7,8,14,15,16,17,18,19,20,21,22,23,24,25,26,27,32,33,46,47,48,54};
    for (int gpio : PINS) {
        if (app_audio_io::is_service_gpio(gpio)) {
            out.printf("GPIO%d reserved=service\n", gpio);
        } else {
            gpio_print_state(out, gpio);
        }
    }
    return 0;
}

static int cmd_set_gpio(Output &out, int argc, char **argv)
{
    if (argc < 3) { out.write("usage: set-gpio <gpio> <0|1>\n"); return 1; }
    return cmd_gpio_write(out, argc, argv);
}

static int cmd_get_gpio(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: get-gpio <gpio>\n"); return 1; }
    return cmd_gpio_read(out, argc, argv);
}

static int cmd_ch1817_status(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    bool ri = app_audio_io::ch1817_ring_active();
    int offhk = app_audio_io::ch1817_offhook_level();
    out.printf("CH1817: RI=%s OFFHK=%d\n", ri ? "RINGING" : "IDLE", offhk);
    return 0;
}

static int cmd_ch1817_onhook(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    esp_err_t err = app_audio_io::ch1817_set_offhook(false);
    if (err != ESP_OK) { out.printf("onhook failed: %s\n", esp_err_to_name(err)); return 1; }
    out.write("OFFHK=0 on-hook\n");
    return 0;
}

static int cmd_ch1817_offhook(Output &out, int argc, char **argv)
{
    bool force = argc > 1 && strcmp(argv[1], "--force") == 0;
    esp_err_t err = app_audio_io::ch1817_answer_safe(force);
    if (err != ESP_OK) { out.printf("offhook refused/failed: %s\n", esp_err_to_name(err)); return 1; }
    out.write("OFFHK=1 off-hook\n");
    return 0;
}

static int cmd_ch1817_autopickup(Output &out, int argc, char **argv)
{
    if (argc < 3) { out.write("usage: ch1817-autopickup <0|1> <delay-ms> [command]\n"); return 1; }
    app_audio_io::Ch1817Config cfg = app_audio_io::ch1817_config();
    cfg.auto_pickup = atoi(argv[1]) != 0;
    cfg.pickup_delay_ms = strtoul(argv[2], nullptr, 10);
    cfg.command[0] = 0;
    if (argc > 3) {
        std::string cmd;
        for (int i = 3; i < argc; ++i) { if (i > 3) cmd += ' '; cmd += argv[i]; }
        strlcpy(cfg.command, cmd.c_str(), sizeof(cfg.command));
    }
    app_audio_io::ch1817_configure(cfg);
    out.printf("autopickup=%s delay=%u command='%s'\n", cfg.auto_pickup ? "on" : "off", static_cast<unsigned>(cfg.pickup_delay_ms), cfg.command);
    return 0;
}

static int cmd_dial(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: dial <digits> [offhook-wait-ms] [tone-ms] [pause-ms] [dac]\n"); return 1; }
    auto dtmf = app_audio_io::dtmf_config();
    auto ch = app_audio_io::ch1817_config();
    uint32_t wait = argc > 2 ? strtoul(argv[2], nullptr, 10) : ch.pickup_delay_ms;
    uint32_t tone = argc > 3 ? strtoul(argv[3], nullptr, 10) : dtmf.tone_ms;
    uint32_t pause = argc > 4 ? strtoul(argv[4], nullptr, 10) : dtmf.pause_ms;
    size_t dac = argc > 5 ? strtoul(argv[5], nullptr, 10) : 0;
    bool direct = argc > 6 && strcmp(argv[6], "--direct") == 0;
    esp_err_t err = app_audio_io::dial_dtmf(dac, argv[1], wait, tone, pause, direct);
    if (err != ESP_OK) { out.printf("dial failed: %s\n", esp_err_to_name(err)); return 1; }
    return 0;
}

static int cmd_gen_tone(Output &out, int argc, char **argv)
{
    auto cfg = app_audio_io::tone_config();
    uint32_t freq = argc > 1 ? strtoul(argv[1], nullptr, 10) : cfg.frequency_hz;
    uint32_t ms = argc > 2 ? strtoul(argv[2], nullptr, 10) : cfg.duration_ms;
    size_t dac = argc > 3 ? strtoul(argv[3], nullptr, 10) : 0;
    uint8_t ch = argc > 4 ? strtoul(argv[4], nullptr, 10) : 0;
    bool direct = argc > 5 && strcmp(argv[5], "--direct") == 0;
    esp_err_t err = direct ? app_audio_io::generate_tone(dac, ch, freq, ms, cfg.amplitude) : app_audio_io::generate_tone_source(freq, ms, cfg.amplitude);
    if (err != ESP_OK) { out.printf("gen-tone failed: %s\n", esp_err_to_name(err)); return 1; }
    return 0;
}

static int cmd_gen_dtmf(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: gen-dtmf <digit> [ms] [dac]\n"); return 1; }
    auto cfg = app_audio_io::dtmf_config();
    size_t dac = argc > 3 ? strtoul(argv[3], nullptr, 10) : 0;
    uint32_t ms = argc > 2 ? strtoul(argv[2], nullptr, 10) : cfg.tone_ms;
    bool direct = argc > 4 && strcmp(argv[4], "--direct") == 0;
    esp_err_t err = direct ? app_audio_io::generate_dtmf(dac, argv[1][0], ms, cfg.amplitude) : app_audio_io::generate_dtmf_source(argv[1][0], ms, cfg.amplitude);
    if (err != ESP_OK) { out.printf("gen-dtmf failed: %s\n", esp_err_to_name(err)); return 1; }
    return 0;
}

static int cmd_record_wav(Output &out, int argc, char **argv)
{
    ESP_LOGI("app_commands", "cmd_record_wav begin argc=%d", argc);
    auto cfg = app_audio_io::recorder_config();
    ESP_LOGI("app_commands", "cmd_record_wav recorder_config loaded");
    std::string path = app_fs::normalize_path(argc > 1 ? argv[1] : cfg.default_path, s_cwd.c_str());
    ESP_LOGI("app_commands", "cmd_record_wav normalized path=%s", path.c_str());
    uint32_t ms = argc > 2 ? strtoul(argv[2], nullptr, 10) : cfg.duration_ms;
    size_t adc = argc > 3 ? strtoul(argv[3], nullptr, 10) : 0;
    uint8_t ch = argc > 4 ? strtoul(argv[4], nullptr, 10) : 0;
    bool bus_mode = argc > 5 && strcmp(argv[5], "--bus") == 0;
    char busname[32];
    snprintf(busname, sizeof(busname), "adc%u.ch%u", static_cast<unsigned>(adc), ch);
    ESP_LOGI("app_commands", "cmd_record_wav calling backend mode=%s ms=%u adc=%u ch=%u", bus_mode ? "bus" : "direct", static_cast<unsigned>(ms), static_cast<unsigned>(adc), static_cast<unsigned>(ch));
    esp_err_t err = bus_mode ? app_audio_io::record_wav_bus(path.c_str(), busname, ms) : app_audio_io::record_wav(path.c_str(), adc, ch, ms);
    ESP_LOGI("app_commands", "cmd_record_wav backend returned err=%s", esp_err_to_name(err));
    if (err != ESP_OK) { out.printf("record-wav failed: %s\n", esp_err_to_name(err)); return 1; }
    out.printf("recorded %s\n", app_fs::display_path(path));
    return 0;
}

static int cmd_adc_debug(Output &out, int argc, char **argv)
{
    if (argc < 3) { out.write("usage: adc-debug <adc-index> <channel>\n"); return 1; }
    size_t adc = strtoul(argv[1], nullptr, 10);
    uint8_t ch = static_cast<uint8_t>(strtoul(argv[2], nullptr, 10));
    auto r = app_audio_io::adc_read_debug(adc, ch);
    auto dbg = app_audio_io::adc_debug_info();
    out.printf("adc%u.ch%u err=%s value=%u\nlast_error=%s last_ok_value=%u min_value=%u max_value=%u\n",
               static_cast<unsigned>(adc), static_cast<unsigned>(ch),
               esp_err_to_name(r.err), static_cast<unsigned>(r.value),
               esp_err_to_name(dbg.last_error),
               static_cast<unsigned>(dbg.last_ok_value),
               static_cast<unsigned>(dbg.min_value),
               static_cast<unsigned>(dbg.max_value));
    return r.err == ESP_OK ? 0 : 1;
}

static int cmd_wav_info(Output &out, int argc, char **argv)
{
    if (argc < 2) { out.write("usage: wav-info <path>\n"); return 1; }
    app_audio_io::WaveInfo info = {};
    char buf[256] = {};
    esp_err_t err = app_audio_io::wav_info(app_fs::normalize_path(argv[1], s_cwd.c_str()).c_str(), &info, buf, sizeof(buf));
    out.write(buf);
    return err == ESP_OK ? 0 : 1;
}

static int cmd_audio(Output &out, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        auto st = app_audio_io::status();
        out.printf("audio io configured=%s running=%s custom_persisted_loaded=%s dac=%u adc=%u rate=%u\n", st.configured ? "yes" : "no", st.running ? "yes" : "no", st.custom_persisted_loaded ? "yes" : "no", static_cast<unsigned>(st.dac_count), static_cast<unsigned>(st.adc_count), static_cast<unsigned>(st.sample_rate));
        return 0;
    }
    if (strcmp(argv[1], "wizard") == 0) {
        return cmd_audio_wizard(out, argc, argv);
    }
    if (strcmp(argv[1], "help") == 0) {
        out.write("audio commands:\n  audio status\n  audio wizard start dac\n  audio wizard start adc\n  audio wizard status\n  audio wizard answer <value>\n  audio wizard save\n  audio wizard cancel\n  audio ports\n  audio routes\n  audio route add <src> <sink>\n  audio route del <src> <sink>\n  audio dsp\n  audio modules\n");
        return 0;
    }
    if (strcmp(argv[1], "config") == 0 && argc >= 3 && strcmp(argv[2], "default") == 0) {
        auto cfg = app_audio::default_mcp_config();
        esp_err_t err = app_audio::configure_mcp(cfg);
        if (err != ESP_OK) { out.printf("audio config default failed: %s\n", esp_err_to_name(err)); return 1; }
        out.write("audio MCP default config applied\n");
        return 0;
    }
    if (strcmp(argv[1], "dtmf") == 0 && argc >= 6 && strcmp(argv[2], "config") == 0) {
        app_audio_io::DtmfConfig cfg{.tone_ms = static_cast<uint32_t>(strtoul(argv[3], nullptr, 10)), .pause_ms = static_cast<uint32_t>(strtoul(argv[4], nullptr, 10)), .amplitude = static_cast<uint16_t>(strtoul(argv[5], nullptr, 10))};
        app_audio_io::configure_dtmf(cfg);
        out.write("dtmf config saved\n"); return 0;
    }
    if (strcmp(argv[1], "tone") == 0 && argc >= 6 && strcmp(argv[2], "config") == 0) {
        app_audio_io::ToneConfig cfg{.frequency_hz = static_cast<uint32_t>(strtoul(argv[3], nullptr, 10)), .duration_ms = static_cast<uint32_t>(strtoul(argv[4], nullptr, 10)), .amplitude = static_cast<uint16_t>(strtoul(argv[5], nullptr, 10))};
        app_audio_io::configure_tone(cfg);
        out.write("tone config saved\n"); return 0;
    }
    if (strcmp(argv[1], "recorder") == 0 && argc >= 5 && strcmp(argv[2], "config") == 0) {
        app_audio_io::RecorderConfig cfg = app_audio_io::recorder_config();
        cfg.duration_ms = strtoul(argv[3], nullptr, 10);
        strlcpy(cfg.default_path, argv[4], sizeof(cfg.default_path));
        app_audio_io::configure_recorder(cfg);
        out.write("recorder config saved\n"); return 0;
    }
    if (strcmp(argv[1], "ch1817") == 0 && argc >= 5 && strcmp(argv[2], "config") == 0) {
        app_audio_io::Ch1817Config cfg = app_audio_io::ch1817_config();
        cfg.auto_pickup = atoi(argv[3]) != 0;
        cfg.pickup_delay_ms = strtoul(argv[4], nullptr, 10);
        app_audio_io::ch1817_configure(cfg);
        app_audio_io::save_configs();
        out.write("ch1817 config saved\n"); return 0;
    }
    if (strcmp(argv[1], "io") == 0 && argc >= 3) {
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (strcmp(argv[2], "start") == 0) err = app_audio_io::start();
        else if (strcmp(argv[2], "stop") == 0) err = app_audio_io::stop();
        if (err != ESP_OK) { out.printf("audio io failed: %s\n", esp_err_to_name(err)); return 1; }
        return 0;
    }
    if (strcmp(argv[1], "adc") == 0 && argc >= 3) {
        esp_err_t err = strcmp(argv[2], "start") == 0 ? app_audio_io::adc_start() : (strcmp(argv[2], "stop") == 0 ? app_audio_io::adc_stop() : ESP_ERR_INVALID_ARG);
        if (err != ESP_OK) { out.printf("audio adc failed: %s\n", esp_err_to_name(err)); return 1; }
        return 0;
    }
    if (strcmp(argv[1], "dac") == 0 && argc >= 3) {
        esp_err_t err = strcmp(argv[2], "start") == 0 ? app_audio_io::dac_start() : (strcmp(argv[2], "stop") == 0 ? app_audio_io::dac_stop() : ESP_ERR_INVALID_ARG);
        if (err != ESP_OK) { out.printf("audio dac failed: %s\n", esp_err_to_name(err)); return 1; }
        return 0;
    }
    if (strcmp(argv[1], "ports") == 0) {
        app_audio_graph::PortInfo ports[32];
        size_t count = app_audio_graph::list_ports(ports, 32);
        out.write("NAME                 DIR        ENABLED\n");
        for (size_t i = 0; i < count && i < 32; ++i) {
            out.printf("%-20s %-10s %s\n", ports[i].name, app_audio_graph::direction_name(ports[i].direction), ports[i].enabled ? "yes" : "no");
        }
        return 0;
    }
    if (strcmp(argv[1], "routes") == 0) {
        app_audio_graph::RouteInfo routes[64];
        size_t count = app_audio_graph::list_routes(routes, 64);
        for (size_t i = 0; i < count && i < 64; ++i) out.printf("%s -> %s %s\n", routes[i].source, routes[i].sink, routes[i].enabled ? "enabled" : "disabled");
        return 0;
    }
    if (strcmp(argv[1], "route") == 0 && argc >= 5) {
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (strcmp(argv[2], "add") == 0) { err = app_audio_graph::connect(argv[3], argv[4]); if (err == ESP_OK) app_audio_io::attach_route(argv[3], argv[4]); }
        else if (strcmp(argv[2], "del") == 0) { err = app_audio_graph::disconnect(argv[3], argv[4]); app_audio_io::detach_route(argv[3], argv[4]); }
        if (err != ESP_OK) { out.printf("audio route failed: %s\n", esp_err_to_name(err)); return 1; }
        return 0;
    }
    if (strcmp(argv[1], "dsp") == 0) {
        app_audio_dsp::EffectInfo effects[16];
        size_t count = app_audio_dsp::list_effects(effects, 16);
        out.write("EFFECT              ENABLED DESCRIPTION\n");
        for (size_t i = 0; i < count && i < 16; ++i) out.printf("%-19s %-7s %s\n", effects[i].name, effects[i].enabled ? "yes" : "no", effects[i].description);
        return 0;
    }
    if (strcmp(argv[1], "modules") == 0) {
        app_modules::ModuleInfo mods[24];
        size_t count = app_modules::list(mods, 24);
        out.write("MODULE              ENABLED DESCRIPTION\n");
        for (size_t i = 0; i < count && i < 24; ++i) out.printf("%-19s %-7s %s\n", mods[i].name, mods[i].enabled ? "yes" : "no", mods[i].description);
        return 0;
    }
    out.write("usage: audio <status|wizard start dac|wizard start adc|wizard status|wizard answer VALUE|wizard save|wizard cancel|ports|routes|route add SRC SINK|route del SRC SINK|dsp|modules>\n");
    return 1;
}

static int cmd_service(Output &out, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        app_services::ServiceInfo infos[32];
        size_t count = app_services::list(infos, 32);
        out.write("NAME              STATE       ENABLED DESCRIPTION\n");
        for (size_t i = 0; i < count && i < 32; ++i) {
            out.printf("%-17s %-11s %-7s %s\n", infos[i].name, app_services::state_name(infos[i].state), infos[i].enabled ? "yes" : "no", infos[i].description);
        }
        return 0;
    }
    if (argc < 3) {
        out.write("usage: service <list|start|stop|restart|enable|disable|status|config|validate> [name]\n");
        return 1;
    }
    esp_err_t err = ESP_OK;
    if (strcmp(argv[1], "start") == 0) {
        err = app_services::start(argv[2]);
    } else if (strcmp(argv[1], "stop") == 0) {
        err = app_services::stop(argv[2]);
    } else if (strcmp(argv[1], "restart") == 0) {
        err = app_services::restart(argv[2]);
    } else if (strcmp(argv[1], "enable") == 0) {
        err = app_services::enable(argv[2]);
    } else if (strcmp(argv[1], "disable") == 0) {
        err = app_services::disable(argv[2]);
    } else if (strcmp(argv[1], "status") == 0) {
        char buf[512];
        if (app_services::get_status_text(argv[2], buf, sizeof(buf)) == ESP_OK) out.write(buf);
        else out.printf("%s: %s\n", argv[2], app_services::state_name(app_services::state(argv[2])));
        return 0;
    } else if (strcmp(argv[1], "config") == 0) {
        char buf[768];
        esp_err_t cfg_err = app_services::get_config_text(argv[2], buf, sizeof(buf));
        if (cfg_err != ESP_OK) { out.printf("service config failed: %s\n", esp_err_to_name(cfg_err)); return 1; }
        out.write(buf);
        return 0;
    } else if (strcmp(argv[1], "validate") == 0) {
        char buf[768];
        esp_err_t val_err = app_services::get_validate_text(argv[2], buf, sizeof(buf));
        if (val_err == ESP_ERR_NOT_SUPPORTED) return 0;
        if (val_err != ESP_OK) { out.printf("service validate failed: %s\n", esp_err_to_name(val_err)); return 1; }
        out.write(buf);
        return 0;
    } else {
        out.write("usage: service <list|start|stop|restart|enable|disable|status|config|validate> [name]\n");
        return 1;
    }
    if (err != ESP_OK) {
        out.printf("service %s %s failed: %s\n", argv[1], argv[2], esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int cmd_echo(Output &out, int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        out.printf("%s%s", i == 1 ? "" : " ", argv[i]);
    }
    out.write("\n");
    return 0;
}

static int cmd_touch(Output &out, int argc, char **argv)
{
    if (argc < 2) {
        out.write("usage: touch <file>\n");
        return 1;
    }
    std::string path = app_fs::normalize_path(argv[1], s_cwd.c_str());
    FILE *f = fopen(path.c_str(), "a");
    if (!f) {
        out.printf("touch: %s: failed\n", argv[1]);
        return 1;
    }
    fclose(f);
    return 0;
}

static int cmd_httpd(Output &out, int argc, char **argv)
{
    (void)argc; (void)argv;
    auto net = app_net::get_status();
    out.printf("HTTP file manager: http://%s/\n", net.ip);
    return 0;
}

static int cmd_selftest(Output &out, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        out.write("services\naudio.io\nmcp3202\ngraph\ndsp\nmodules\n");
        return 0;
    }
    if (strcmp(argv[1], "run") == 0 && argc >= 3) {
        return run_named_selftest(argv[2], out);
    }
    if (strcmp(argv[1], "run-all") == 0) {
        int rc = 0;
        static const char *TESTS[] = {"services", "audio.io", "mcp3202", "graph", "dsp", "modules"};
        for (const char *name : TESTS) {
            if (run_named_selftest(name, out) != 0) rc = 1;
        }
        return rc;
    }
    if (strcmp(argv[1], "status") == 0) {
        for (const auto &slot : s_selftest_results) {
            if (!slot.valid) continue;
            out.printf("%s %s\n%s", slot.name, slot.err == ESP_OK ? "pass" : esp_err_to_name(slot.err), slot.detail);
        }
        return 0;
    }
    out.write("usage: selftest <list|run <name>|run-all|status>\n");
    return 1;
}

static const CommandDef COMMANDS[] = {
    {"ping", "ICMP ping: ping <host> [count]", cmd_ping},
    {"ip", "Show Ethernet IPv4 status", cmd_ip},
    {"reboot", "Reboot MCU", cmd_reboot},
    {"pwd", "Print current LittleFS directory", cmd_pwd},
    {"cd", "Change LittleFS directory", cmd_cd},
    {"ls", "List files: ls [path]", cmd_ls},
    {"cat", "Print file: cat <file>", cmd_cat},
    {"rm", "Remove file: rm <file>", cmd_rm},
    {"mv", "Rename/move file: mv <old> <new>", cmd_mv},
    {"cp", "Copy file: cp <src> <dst>", cmd_cp},
    {"mkdir", "Create directory: mkdir <dir>", cmd_mkdir},
    {"rmdir", "Remove empty directory: rmdir <dir>", cmd_rmdir},
    {"df", "Show filesystem usage", cmd_df},
    {"heap", "Show heap usage", cmd_heap},
    {"service", "Manage runtime services", cmd_service},
    {"audio", "Inspect/configure audio framework skeleton", cmd_audio},
    {"gen-tone", "Generate DAC sine tone: gen-tone <freq> <ms> [dac] [ch]", cmd_gen_tone},
    {"dial", "Offhook then dial DTMF digits", cmd_dial},
    {"ch1817-status", "CH1817 status (RI/OFFHK)", cmd_ch1817_status},
    {"ch1817-onhook", "Set CH1817 on-hook", cmd_ch1817_onhook},
    {"ch1817-offhook", "Set CH1817 off-hook safely; --force overrides RI", cmd_ch1817_offhook},
    {"ch1817-autopickup", "Configure RI interrupt auto-pickup", cmd_ch1817_autopickup},
    {"gen-dtmf", "Generate DTMF on DAC: gen-dtmf <digit> <ms> [dac]", cmd_gen_dtmf},
    {"record-wav", "Record ADC samples to WAV: record-wav <path> <ms> [adc] [ch] [--bus]", cmd_record_wav},
    {"wav-info", "Inspect WAV file headers: wav-info <path>", cmd_wav_info},
    {"gpio-mode", "Configure GPIO mode: gpio-mode <gpio> <floating|in|out>", cmd_gpio_mode},
    {"gpio-read", "Read GPIO level: gpio-read <gpio>", cmd_gpio_read},
    {"gpio-write", "Set GPIO output: gpio-write <gpio> <0|1>", cmd_gpio_write},
    {"gpio-state", "Show GPIO mode/value: gpio-state <gpio>", cmd_gpio_state},
    {"gpio-list", "List exposed GPIO mode/value states", cmd_gpio_list},
    {"adc-debug", "Read ADC with debug status: adc-debug <adc-index> <ch>", cmd_adc_debug},
    {"set-gpio", "Legacy: set exposed GPIO output", cmd_set_gpio},
    {"get-gpio", "Legacy: read exposed GPIO input", cmd_get_gpio},
    {"echo", "Echo arguments", cmd_echo},
    {"touch", "Create empty file if missing", cmd_touch},
    {"httpd", "Show HTTP file manager URL", cmd_httpd},
    {"selftest", "Run built-in validation tests", cmd_selftest},
};

const CommandDef *commands(size_t *count)
{
    if (count) {
        *count = sizeof(COMMANDS) / sizeof(COMMANDS[0]);
    }
    return COMMANDS;
}

int run_command(Output &out, int argc, char **argv)
{
    if (argc <= 0 || !argv || !argv[0]) {
        return 0;
    }
    size_t count = 0;
    const CommandDef *defs = commands(&count);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(argv[0], defs[i].name) == 0) {
            return defs[i].handler(out, argc, argv);
        }
    }
    out.printf("Unknown command: %s\n", argv[0]);
    return 1;
}

int run_command_line(const char *line, Output &out)
{
    if (!line) {
        return 1;
    }
    std::string mutable_line(line);
    std::vector<char *> argv;
    char *save = nullptr;
    char *tok = strtok_r(mutable_line.data(), " \t\r\n", &save);
    while (tok && argv.size() < 16) {
        argv.push_back(tok);
        tok = strtok_r(nullptr, " \t\r\n", &save);
    }
    if (argv.empty()) {
        return 0;
    }
    return run_command(out, static_cast<int>(argv.size()), argv.data());
}

} // namespace app_commands
