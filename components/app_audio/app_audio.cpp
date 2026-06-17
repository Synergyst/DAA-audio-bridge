#include "app_audio.hpp"

#include "app_audio_dsp.hpp"
#include "app_audio_graph.hpp"
#include "app_audio_io.hpp"
#include "app_modules.hpp"
#include "app_services.hpp"
#include "esp_log.h"

namespace app_audio {

static const char *TAG = "app_audio";
static bool s_initialized = false;
static bool s_running = false;
static bool s_router_running = false;
static bool s_patchbay_running = false;
static bool s_dsp_running = false;
static bool s_modules_running = false;
static bool s_audio_io_running = false;
static bool s_audio_adc_running = false;
static bool s_audio_dac_running = false;

extern "C" void app_audio_dsp_register_builtin_effects(void);

static void migrate_audio_service_policy()
{
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.io"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.io.adc"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.io.dac"));
    auto st = app_audio_io::status();
    auto cfg = app_audio_io::current_config();
    const char *adc3202_names[] = {"audio.io.mcp3202.0", "audio.io.mcp3202.1", "audio.io.mcp3202.2", "audio.io.mcp3202.3"};
    const char *adc3002_names[] = {"audio.io.mcp3002.0", "audio.io.mcp3002.1", "audio.io.mcp3002.2", "audio.io.mcp3002.3"};
    const char *dac_names[] = {"audio.io.mcp4922.0", "audio.io.mcp4922.1", "audio.io.mcp4922.2", "audio.io.mcp4922.3"};
    for (size_t i = 0; i < st.adc_count && i < 4; ++i) ESP_ERROR_CHECK(app_services::ensure_enabled(cfg.adc_driver[i] == app_audio_io::AdcDriver::MCP3002 ? adc3002_names[i] : adc3202_names[i]));
    for (size_t i = 0; i < st.dac_count && i < 4; ++i) ESP_ERROR_CHECK(app_services::ensure_enabled(dac_names[i]));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.io.ch1817"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.router"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.patchbay"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.dsp"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.modules"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.dtmf"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.tone"));
    ESP_ERROR_CHECK(app_services::ensure_enabled("audio.recorder"));
}

static void apply_boot_service_policy()
{
    if (app_services::is_enabled("audio")) {
        app_services::start("audio");
    }
    if (app_services::is_enabled("audio.io")) {
        app_services::start("audio.io");
    }
    {
        auto st = app_audio_io::status();
        auto cfg = app_audio_io::current_config();
        const char *adc3202_names[] = {"audio.io.mcp3202.0", "audio.io.mcp3202.1", "audio.io.mcp3202.2", "audio.io.mcp3202.3"};
        const char *adc3002_names[] = {"audio.io.mcp3002.0", "audio.io.mcp3002.1", "audio.io.mcp3002.2", "audio.io.mcp3002.3"};
        const char *dac_names[] = {"audio.io.mcp4922.0", "audio.io.mcp4922.1", "audio.io.mcp4922.2", "audio.io.mcp4922.3"};
        for (size_t i = 0; i < st.adc_count && i < 4; ++i) { const char *name = cfg.adc_driver[i] == app_audio_io::AdcDriver::MCP3002 ? adc3002_names[i] : adc3202_names[i]; if (app_services::is_enabled(name)) app_services::start(name); }
        for (size_t i = 0; i < st.dac_count && i < 4; ++i) if (app_services::is_enabled(dac_names[i])) app_services::start(dac_names[i]);
    }
    if (app_services::is_enabled("audio.io.ch1817")) {
        app_services::start("audio.io.ch1817");
    }
    if (app_services::is_enabled("audio.router")) {
        app_services::start("audio.router");
    }
    if (app_services::is_enabled("audio.patchbay")) {
        app_services::start("audio.patchbay");
    }
    if (app_services::is_enabled("audio.dsp")) {
        app_services::start("audio.dsp");
    }
    if (app_services::is_enabled("audio.modules")) {
        app_services::start("audio.modules");
    }
}

static esp_err_t router_start() { s_router_running = true; return ESP_OK; }
static esp_err_t router_stop() { s_router_running = false; return ESP_OK; }
static esp_err_t patchbay_start() { s_patchbay_running = true; return ESP_OK; }
static esp_err_t patchbay_stop() { s_patchbay_running = false; return ESP_OK; }
static esp_err_t dsp_service_start() { s_dsp_running = true; return ESP_OK; }
static esp_err_t dsp_service_stop() { s_dsp_running = false; return ESP_OK; }
static esp_err_t modules_service_start() { s_modules_running = true; return ESP_OK; }
static esp_err_t modules_service_stop() { s_modules_running = false; return ESP_OK; }

static esp_err_t audio_start()
{
    s_running = true;
    return ESP_OK;
}

static esp_err_t audio_stop()
{
    s_running = false;
    app_audio_io::stop();
    return ESP_OK;
}

static bool any_adc_driver_enabled()
{
    const char *names3202[] = {"audio.io.mcp3202.0", "audio.io.mcp3202.1", "audio.io.mcp3202.2", "audio.io.mcp3202.3"};
    const char *names3002[] = {"audio.io.mcp3002.0", "audio.io.mcp3002.1", "audio.io.mcp3002.2", "audio.io.mcp3002.3"};
    auto st = app_audio_io::status();
    auto cfg = app_audio_io::current_config();
    for (size_t i = 0; i < st.adc_count && i < 4; ++i) if (app_services::is_enabled(cfg.adc_driver[i] == app_audio_io::AdcDriver::MCP3002 ? names3002[i] : names3202[i])) return true;
    return false;
}

static bool any_dac_driver_enabled()
{
    const char *names[] = {"audio.io.mcp4922.0", "audio.io.mcp4922.1", "audio.io.mcp4922.2", "audio.io.mcp4922.3"};
    auto st = app_audio_io::status();
    for (size_t i = 0; i < st.dac_count && i < 4; ++i) if (app_services::is_enabled(names[i])) return true;
    return false;
}

static esp_err_t io_start()
{
    esp_err_t err = app_audio_io::start();
    if (err == ESP_OK) s_audio_io_running = true;
    return err;
}

static esp_err_t io_stop()
{
    s_audio_io_running = false;
    s_audio_adc_running = false;
    s_audio_dac_running = false;
    return app_audio_io::stop();
}

static esp_err_t adc_service_start()
{
    if (!any_adc_driver_enabled()) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = app_audio_io::adc_start();
    if (err == ESP_OK) s_audio_adc_running = true;
    return err;
}

static esp_err_t adc_service_stop()
{
    s_audio_adc_running = false;
    return app_audio_io::adc_stop();
}

static esp_err_t dac_service_start()
{
    if (!any_dac_driver_enabled()) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = app_audio_io::dac_start();
    if (err == ESP_OK) s_audio_dac_running = true;
    return err;
}

static esp_err_t dac_service_stop()
{
    s_audio_dac_running = false;
    return app_audio_io::dac_stop();
}

static esp_err_t audio_io_validate_text(char *buf, size_t len) { return app_audio_io::audio_io_validate_text(buf, len); }
static esp_err_t mcp3202_status_0(char *buf, size_t len) { return app_audio_io::mcp3202_device_text(0, buf, len); }
static esp_err_t mcp3202_status_1(char *buf, size_t len) { return app_audio_io::mcp3202_device_text(1, buf, len); }
static esp_err_t mcp3202_status_2(char *buf, size_t len) { return app_audio_io::mcp3202_device_text(2, buf, len); }
static esp_err_t mcp3202_status_3(char *buf, size_t len) { return app_audio_io::mcp3202_device_text(3, buf, len); }
static esp_err_t mcp3202_validate_0(char *buf, size_t len) { return app_audio_io::mcp3202_validate_text(0, buf, len); }
static esp_err_t mcp3202_validate_1(char *buf, size_t len) { return app_audio_io::mcp3202_validate_text(1, buf, len); }
static esp_err_t mcp3202_validate_2(char *buf, size_t len) { return app_audio_io::mcp3202_validate_text(2, buf, len); }
static esp_err_t mcp3202_validate_3(char *buf, size_t len) { return app_audio_io::mcp3202_validate_text(3, buf, len); }
static esp_err_t mcp3002_status_0(char *buf, size_t len) { return app_audio_io::mcp3002_device_text(0, buf, len); }
static esp_err_t mcp3002_status_1(char *buf, size_t len) { return app_audio_io::mcp3002_device_text(1, buf, len); }
static esp_err_t mcp3002_status_2(char *buf, size_t len) { return app_audio_io::mcp3002_device_text(2, buf, len); }
static esp_err_t mcp3002_status_3(char *buf, size_t len) { return app_audio_io::mcp3002_device_text(3, buf, len); }
static esp_err_t mcp3002_validate_0(char *buf, size_t len) { return app_audio_io::mcp3002_validate_text(0, buf, len); }
static esp_err_t mcp3002_validate_1(char *buf, size_t len) { return app_audio_io::mcp3002_validate_text(1, buf, len); }
static esp_err_t mcp3002_validate_2(char *buf, size_t len) { return app_audio_io::mcp3002_validate_text(2, buf, len); }
static esp_err_t mcp3002_validate_3(char *buf, size_t len) { return app_audio_io::mcp3002_validate_text(3, buf, len); }
static esp_err_t mcp4922_status_0(char *buf, size_t len) { return app_audio_io::mcp4922_device_text(0, buf, len); }
static esp_err_t mcp4922_status_1(char *buf, size_t len) { return app_audio_io::mcp4922_device_text(1, buf, len); }
static esp_err_t mcp4922_status_2(char *buf, size_t len) { return app_audio_io::mcp4922_device_text(2, buf, len); }
static esp_err_t mcp4922_status_3(char *buf, size_t len) { return app_audio_io::mcp4922_device_text(3, buf, len); }
static esp_err_t mcp4922_validate_0(char *buf, size_t len) { return app_audio_io::mcp4922_validate_text(0, buf, len); }
static esp_err_t mcp4922_validate_1(char *buf, size_t len) { return app_audio_io::mcp4922_validate_text(1, buf, len); }
static esp_err_t mcp4922_validate_2(char *buf, size_t len) { return app_audio_io::mcp4922_validate_text(2, buf, len); }
static esp_err_t mcp4922_validate_3(char *buf, size_t len) { return app_audio_io::mcp4922_validate_text(3, buf, len); }

static void register_mcp_device_services()
{
    auto st = app_audio_io::status();
    auto cfg = app_audio_io::current_config();
    const char *adc3202_names[] = {"audio.io.mcp3202.0", "audio.io.mcp3202.1", "audio.io.mcp3202.2", "audio.io.mcp3202.3"};
    const char *adc3202_desc[] = {"MCP3202 ADC device 0", "MCP3202 ADC device 1", "MCP3202 ADC device 2", "MCP3202 ADC device 3"};
    app_services::ServiceTextCallback adc3202_status[] = {mcp3202_status_0, mcp3202_status_1, mcp3202_status_2, mcp3202_status_3};
    app_services::ServiceValidateCallback adc3202_validate[] = {mcp3202_validate_0, mcp3202_validate_1, mcp3202_validate_2, mcp3202_validate_3};
    const char *adc3002_names[] = {"audio.io.mcp3002.0", "audio.io.mcp3002.1", "audio.io.mcp3002.2", "audio.io.mcp3002.3"};
    const char *adc3002_desc[] = {"MCP3002 ADC device 0", "MCP3002 ADC device 1", "MCP3002 ADC device 2", "MCP3002 ADC device 3"};
    app_services::ServiceTextCallback adc3002_status[] = {mcp3002_status_0, mcp3002_status_1, mcp3002_status_2, mcp3002_status_3};
    app_services::ServiceValidateCallback adc3002_validate[] = {mcp3002_validate_0, mcp3002_validate_1, mcp3002_validate_2, mcp3002_validate_3};
    for (size_t i = 0; i < st.adc_count && i < 4; ++i) {
        bool is3002 = cfg.adc_driver[i] == app_audio_io::AdcDriver::MCP3002;
        app_services::register_service(app_services::ServiceDef{.name = is3002 ? adc3002_names[i] : adc3202_names[i], .description = is3002 ? adc3002_desc[i] : adc3202_desc[i], .start = io_start, .stop = io_stop, .status = is3002 ? adc3002_status[i] : adc3202_status[i], .config = is3002 ? adc3002_status[i] : adc3202_status[i], .validate = is3002 ? adc3002_validate[i] : adc3202_validate[i]});
    }
    const char *dac_names[] = {"audio.io.mcp4922.0", "audio.io.mcp4922.1", "audio.io.mcp4922.2", "audio.io.mcp4922.3"};
    const char *dac_desc[] = {"MCP4922 DAC device 0", "MCP4922 DAC device 1", "MCP4922 DAC device 2", "MCP4922 DAC device 3"};
    app_services::ServiceTextCallback dac_status[] = {mcp4922_status_0, mcp4922_status_1, mcp4922_status_2, mcp4922_status_3};
    app_services::ServiceValidateCallback dac_validate[] = {mcp4922_validate_0, mcp4922_validate_1, mcp4922_validate_2, mcp4922_validate_3};
    for (size_t i = 0; i < st.dac_count && i < 4; ++i) {
        app_services::register_service(app_services::ServiceDef{.name = dac_names[i], .description = dac_desc[i], .start = io_start, .stop = io_stop, .status = dac_status[i], .config = dac_status[i], .validate = dac_validate[i]});
    }
}

static esp_err_t ch1817_service_start()
{
    return app_audio_io::ch1817_start();
}

static esp_err_t ch1817_service_stop()
{
    return app_audio_io::ch1817_stop();
}

static esp_err_t tone_service_start()
{
    return dac_service_start();
}

static esp_err_t tone_service_stop()
{
    return dac_service_stop();
}

static esp_err_t dtmf_service_start()
{
    return dac_service_start();
}

static esp_err_t dtmf_service_stop()
{
    return dac_service_stop();
}

static esp_err_t recorder_service_start()
{
    return adc_service_start();
}

static esp_err_t recorder_service_stop()
{
    return adc_service_stop();
}

static esp_err_t router_status_text(char *buf, size_t len)
{
    app_audio_graph::RouteInfo routes[64];
    size_t count = app_audio_graph::list_routes(routes, 64);
    snprintf(buf, len, "framework_running=%s\nroutes=%u\n", s_router_running ? "yes" : "no", static_cast<unsigned>(count));
    return ESP_OK;
}

static esp_err_t router_validate_text(char *buf, size_t len)
{
    char tmp[256] = {};
    esp_err_t err = app_audio_graph::validate(tmp, sizeof(tmp));
    if (err == ESP_OK) snprintf(buf, len, "framework_running=%s\n%s", s_router_running ? "yes" : "no", tmp);
    return err;
}

static esp_err_t patchbay_status_text(char *buf, size_t len)
{
    app_audio_graph::PortInfo ports[32];
    size_t count = app_audio_graph::list_ports(ports, 32);
    snprintf(buf, len, "framework_running=%s\nports=%u\n", s_patchbay_running ? "yes" : "no", static_cast<unsigned>(count));
    return ESP_OK;
}

static esp_err_t patchbay_validate_text(char *buf, size_t len)
{
    char tmp[256] = {};
    esp_err_t err = app_audio_graph::validate(tmp, sizeof(tmp));
    if (err == ESP_OK) snprintf(buf, len, "framework_running=%s\n%s", s_patchbay_running ? "yes" : "no", tmp);
    return err;
}

static esp_err_t dsp_status_text(char *buf, size_t len)
{
    app_audio_dsp::EffectInfo effects[16];
    size_t count = app_audio_dsp::list_effects(effects, 16);
    snprintf(buf, len, "framework_running=%s\neffects=%u\nchain_length=%u\n", s_dsp_running ? "yes" : "no", static_cast<unsigned>(count), static_cast<unsigned>(app_audio_dsp::chain_length()));
    return ESP_OK;
}

static esp_err_t dsp_validate_text(char *buf, size_t len)
{
    char tmp[256] = {};
    esp_err_t err = app_audio_dsp::validate(tmp, sizeof(tmp));
    if (err == ESP_OK) snprintf(buf, len, "framework_running=%s\n%s", s_dsp_running ? "yes" : "no", tmp);
    return err;
}

static esp_err_t modules_status_text(char *buf, size_t len)
{
    app_modules::ModuleInfo mods[24];
    size_t count = app_modules::list(mods, 24);
    snprintf(buf, len, "framework_running=%s\nmodules=%u\n", s_modules_running ? "yes" : "no", static_cast<unsigned>(count));
    return ESP_OK;
}

static esp_err_t modules_validate_text(char *buf, size_t len)
{
    char tmp[256] = {};
    esp_err_t err = app_modules::validate(tmp, sizeof(tmp));
    if (err == ESP_OK) snprintf(buf, len, "framework_running=%s\n%s", s_modules_running ? "yes" : "no", tmp);
    return err;
}

static esp_err_t module_placeholder_enable()
{
    ESP_LOGI(TAG, "placeholder compiled-in audio module enabled");
    return ESP_OK;
}

static esp_err_t module_placeholder_disable()
{
    ESP_LOGI(TAG, "placeholder compiled-in audio module disabled");
    return ESP_OK;
}

esp_err_t init()
{
    if (s_initialized) return ESP_OK;
    app_audio_io::config_init();
    auto io_status = app_audio_io::status();
    if (!io_status.custom_persisted_loaded) {
        ESP_LOGI(TAG, "No custom persisted audio IO config found; applying default MCP pin map");
        ESP_ERROR_CHECK(app_audio_io::configure_mcp(app_audio_io::default_config()));
    } else {
        ESP_LOGI(TAG, "Loaded custom persisted audio IO config");
    }

    app_services::register_service(app_services::ServiceDef{.name = "audio", .description = "Audio root service", .start = audio_start, .stop = audio_stop});
    app_services::register_service(app_services::ServiceDef{.name = "audio.router", .description = "Audio router service", .start = router_start, .stop = router_stop, .status = router_status_text, .config = router_status_text, .validate = router_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.patchbay", .description = "Audio patchbay service", .start = patchbay_start, .stop = patchbay_stop, .status = patchbay_status_text, .config = patchbay_status_text, .validate = patchbay_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.dsp", .description = "Audio DSP chain service", .start = dsp_service_start, .stop = dsp_service_stop, .status = dsp_status_text, .config = dsp_status_text, .validate = dsp_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.io", .description = "Audio IO parent service", .start = io_start, .stop = io_stop, .status = app_audio_io::mcp_config_text, .config = app_audio_io::mcp_config_text, .validate = audio_io_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.io.adc", .description = "ADC aggregate sub-service; requires at least one ADC driver sub-service", .start = adc_service_start, .stop = adc_service_stop, .status = app_audio_io::mcp_config_text, .config = app_audio_io::mcp_config_text, .validate = audio_io_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.io.dac", .description = "DAC aggregate sub-service; requires at least one DAC driver sub-service", .start = dac_service_start, .stop = dac_service_stop, .status = app_audio_io::mcp_config_text, .config = app_audio_io::mcp_config_text, .validate = audio_io_validate_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.io.ch1817", .description = "CH1817 DAA hook/ring service", .start = ch1817_service_start, .stop = ch1817_service_stop, .status = app_audio_io::ch1817_config_text, .config = app_audio_io::ch1817_config_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.dtmf", .description = "DTMF generation defaults", .start = dtmf_service_start, .stop = dtmf_service_stop, .status = app_audio_io::dtmf_config_text, .config = app_audio_io::dtmf_config_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.tone", .description = "Tone generation defaults", .start = tone_service_start, .stop = tone_service_stop, .status = app_audio_io::tone_config_text, .config = app_audio_io::tone_config_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.recorder", .description = "WAV recorder defaults", .start = recorder_service_start, .stop = recorder_service_stop, .status = app_audio_io::recorder_config_text, .config = app_audio_io::recorder_config_text});
    app_services::register_service(app_services::ServiceDef{.name = "audio.modules", .description = "Audio compiled module parent service", .start = modules_service_start, .stop = modules_service_stop, .status = modules_status_text, .config = modules_status_text, .validate = modules_validate_text});

    app_modules::register_module(app_modules::ModuleDef{.name = "audio.placeholder", .description = "Placeholder compiled-in audio module", .enable = module_placeholder_enable, .disable = module_placeholder_disable});
    register_mcp_device_services();
    ESP_ERROR_CHECK(app_services::load_persisted_state());
    if (!app_services::is_enabled("audio") && !app_services::is_enabled("audio.io") && !app_services::is_enabled("audio.io.adc") && !app_services::is_enabled("audio.io.dac")) {
        ESP_LOGI(TAG, "No persisted audio service policy found; seeding default enabled audio stack");
        ESP_ERROR_CHECK(app_services::seed_default_state());
    }
    ESP_LOGI(TAG, "Applying audio service policy migration for current baseline");
    migrate_audio_service_policy();

    app_audio_graph::register_port("dsp.voice_in", app_audio_graph::PortDirection::PROCESSOR);
    app_audio_graph::register_port("dsp.voice_out", app_audio_graph::PortDirection::PROCESSOR);
    app_audio_graph::set_port_enabled("dsp.voice_in", true);
    app_audio_graph::set_port_enabled("dsp.voice_out", true);

    app_audio_dsp_register_builtin_effects();
    app_audio_io::ch1817_init();
    apply_boot_service_policy();

    s_initialized = true;
    ESP_LOGI(TAG, "Audio framework initialized; baseline audio services configured and policy applied");
    return ESP_OK;
}

esp_err_t start()
{
    return audio_start();
}

esp_err_t stop()
{
    return audio_stop();
}

app_audio_io::McpConfig default_mcp_config()
{
    return app_audio_io::default_config();
}

esp_err_t configure_mcp(const app_audio_io::McpConfig &cfg)
{
    return app_audio_io::configure_mcp(cfg);
}

} // namespace app_audio
