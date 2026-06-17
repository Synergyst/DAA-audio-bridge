#include "app_console.hpp"

#include <string>

#include "app_commands.hpp"
#include "app_shell.hpp"
#include "esp_check.h"
#include "esp_console.h"

namespace app_console {

static int console_command_thunk(void *context, int argc, char **argv)
{
    auto *def = static_cast<const app_commands::CommandDef *>(context);
    app_commands::StdoutOutput out;
    return def->handler(out, argc, argv);
}

static int shell_command_thunk(int argc, char **argv)
{
    app_commands::StdoutOutput out;
    std::string line;
    for (int i = 1; i < argc; ++i) {
        if (i > 1) {
            line += ' ';
        }
        line += argv[i];
    }
    return app_shell::run_line(line.c_str(), out);
}

static void register_commands()
{
    esp_console_register_help_command();

    esp_console_cmd_t shell_cmd = {
        .command = "sh",
        .help = "Run shell line with variables, sequencing, conditionals, pipes: sh <line>",
        .hint = nullptr,
        .func = shell_command_thunk,
        .argtable = nullptr,
        .func_w_context = nullptr,
        .context = nullptr
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&shell_cmd));

    size_t count = 0;
    const app_commands::CommandDef *defs = app_commands::commands(&count);
    for (size_t i = 0; i < count; ++i) {
        esp_console_cmd_t cmd = {
            .command = defs[i].name,
            .help = defs[i].help,
            .hint = nullptr,
            .func = nullptr,
            .argtable = nullptr,
            .func_w_context = console_command_thunk,
            .context = const_cast<app_commands::CommandDef *>(&defs[i])
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
    }
}

esp_err_t start()
{
    esp_console_repl_t *repl = nullptr;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "p4-eth> ";
    repl_config.max_cmdline_length = 256;

    register_commands();

#if defined(CONFIG_ESP_CONSOLE_USB_CDC)
    esp_console_dev_usb_cdc_config_t hw_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_usb_cdc(&hw_config, &repl_config, &repl), "app_console", "USB CDC REPL failed");
#elif defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    esp_console_dev_usb_serial_jtag_config_t hw_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_usb_serial_jtag(&hw_config, &repl_config, &repl), "app_console", "USB Serial/JTAG REPL failed");
#elif defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM)
    esp_console_dev_uart_config_t hw_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    hw_config.baud_rate = 115200;
    ESP_RETURN_ON_ERROR(esp_console_new_repl_uart(&hw_config, &repl_config, &repl), "app_console", "UART REPL failed");
#else
#error No supported ESP console device is enabled
#endif

    return esp_console_start_repl(repl);
}

} // namespace app_console
