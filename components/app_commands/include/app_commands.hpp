#pragma once

#include <string>

#include "esp_err.h"

namespace app_commands {

class Output {
public:
    virtual ~Output() = default;
    virtual void write(const char *s) = 0;
    void printf(const char *fmt, ...);
};

class StringOutput final : public Output {
public:
    void write(const char *s) override;
    const std::string &str() const;
private:
    std::string buffer_;
};

class StdoutOutput final : public Output {
public:
    void write(const char *s) override;
};

using CommandHandler = int (*)(Output &out, int argc, char **argv);

struct CommandDef {
    const char *name;
    const char *help;
    CommandHandler handler;
};

const CommandDef *commands(size_t *count);
int run_command(Output &out, int argc, char **argv);
int run_command_line(const char *line, Output &out);

} // namespace app_commands
