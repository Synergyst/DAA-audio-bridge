#pragma once

#include <string>
#include <vector>

#include "app_commands.hpp"

namespace app_shell {

struct EnvVar {
    std::string name;
    std::string value;
};

int run_line(const char *line, app_commands::Output &out);
void set_env(const char *name, const char *value);
bool get_env(const char *name, std::string &value);
bool unset_env(const char *name);
std::vector<EnvVar> env();

} // namespace app_shell
