#include "app_shell.hpp"

#include <cctype>
#include <cstring>
#include <map>
#include <sstream>

namespace app_shell {

static std::map<std::string, std::string> s_env = {
    {"PATH", "/bin:/usr/bin"},
    {"PS1", "p4-eth> "},
};

void set_env(const char *name, const char *value)
{
    if (name && name[0]) {
        s_env[name] = value ? value : "";
    }
}

bool get_env(const char *name, std::string &value)
{
    auto it = s_env.find(name ? name : "");
    if (it == s_env.end()) {
        return false;
    }
    value = it->second;
    return true;
}

bool unset_env(const char *name)
{
    return s_env.erase(name ? name : "") > 0;
}

std::vector<EnvVar> env()
{
    std::vector<EnvVar> vars;
    for (const auto &kv : s_env) {
        vars.push_back(EnvVar{.name = kv.first, .value = kv.second});
    }
    return vars;
}

static std::string trim(const std::string &s)
{
    size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first]))) {
        ++first;
    }
    size_t last = s.size();
    while (last > first && std::isspace(static_cast<unsigned char>(s[last - 1]))) {
        --last;
    }
    return s.substr(first, last - first);
}

static std::vector<std::string> split_unquoted(const std::string &line, char sep)
{
    std::vector<std::string> parts;
    std::string cur;
    bool in_single = false;
    bool in_double = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '\'' && !in_double) {
            in_single = !in_single;
        } else if (c == '"' && !in_single) {
            in_double = !in_double;
        }
        if (c == sep && !in_single && !in_double) {
            parts.push_back(trim(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    parts.push_back(trim(cur));
    return parts;
}

static std::vector<std::string> tokenize(const std::string &line)
{
    std::vector<std::string> tokens;
    std::string cur;
    bool in_single = false;
    bool in_double = false;
    bool escaping = false;

    for (char c : line) {
        if (escaping) {
            cur.push_back(c);
            escaping = false;
            continue;
        }
        if (c == '\\') {
            escaping = true;
            continue;
        }
        if (c == '\'' && !in_double) {
            in_single = !in_single;
            continue;
        }
        if (c == '"' && !in_single) {
            in_double = !in_double;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c)) && !in_single && !in_double) {
            if (!cur.empty()) {
                tokens.push_back(cur);
                cur.clear();
            }
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) {
        tokens.push_back(cur);
    }
    return tokens;
}

static std::string expand_vars(const std::string &s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '$') {
            out.push_back(s[i]);
            continue;
        }
        ++i;
        std::string name;
        if (i < s.size() && s[i] == '{') {
            ++i;
            while (i < s.size() && s[i] != '}') {
                name.push_back(s[i++]);
            }
        } else {
            while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_')) {
                name.push_back(s[i++]);
            }
            --i;
        }
        std::string value;
        if (get_env(name.c_str(), value)) {
            out += value;
        }
    }
    return out;
}

static int run_simple(const std::string &cmd, app_commands::Output &out)
{
    std::vector<std::string> args_str = tokenize(expand_vars(cmd));
    if (args_str.empty()) {
        return 0;
    }

    if (args_str[0] == "export") {
        for (size_t i = 1; i < args_str.size(); ++i) {
            size_t eq = args_str[i].find('=');
            if (eq == std::string::npos) {
                set_env(args_str[i].c_str(), "");
            } else {
                set_env(args_str[i].substr(0, eq).c_str(), args_str[i].substr(eq + 1).c_str());
            }
        }
        return 0;
    }
    if (args_str[0] == "unset") {
        for (size_t i = 1; i < args_str.size(); ++i) {
            unset_env(args_str[i].c_str());
        }
        return 0;
    }
    if (args_str[0] == "env" || args_str[0] == "set") {
        for (const auto &var : env()) {
            out.printf("%s=%s\n", var.name.c_str(), var.value.c_str());
        }
        return 0;
    }

    std::vector<char *> argv;
    for (auto &arg : args_str) {
        argv.push_back(arg.data());
    }
    return app_commands::run_command(out, static_cast<int>(argv.size()), argv.data());
}

static std::vector<std::string> lines_of(const std::string &s)
{
    std::vector<std::string> lines;
    std::stringstream ss(s);
    std::string line;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }
    return lines;
}

static int apply_pipe_filter(const std::string &filter_cmd, const std::string &input, app_commands::Output &out)
{
    std::vector<std::string> args = tokenize(expand_vars(filter_cmd));
    if (args.empty()) {
        out.write(input.c_str());
        return 0;
    }

    if (args[0] == "grep") {
        if (args.size() < 2) {
            return 1;
        }
        for (const auto &line : lines_of(input)) {
            if (line.find(args[1]) != std::string::npos) {
                out.printf("%s\n", line.c_str());
            }
        }
        return 0;
    }
    if (args[0] == "head") {
        int max_lines = args.size() >= 2 ? atoi(args[1].c_str()) : 10;
        int count = 0;
        for (const auto &line : lines_of(input)) {
            if (count++ >= max_lines) {
                break;
            }
            out.printf("%s\n", line.c_str());
        }
        return 0;
    }
    if (args[0] == "tail") {
        int max_lines = args.size() >= 2 ? atoi(args[1].c_str()) : 10;
        auto lines = lines_of(input);
        size_t start = lines.size() > static_cast<size_t>(max_lines) ? lines.size() - static_cast<size_t>(max_lines) : 0;
        for (size_t i = start; i < lines.size(); ++i) {
            out.printf("%s\n", lines[i].c_str());
        }
        return 0;
    }
    if (args[0] == "wc") {
        auto lines = lines_of(input);
        size_t words = 0;
        bool in_word = false;
        for (char c : input) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                in_word = false;
            } else if (!in_word) {
                ++words;
                in_word = true;
            }
        }
        out.printf("%u %u %u\n", static_cast<unsigned>(lines.size()), static_cast<unsigned>(words), static_cast<unsigned>(input.size()));
        return 0;
    }

    out.write(input.c_str());
    out.printf("\npipe: unsupported filter: %s\n", args[0].c_str());
    return 1;
}

static int run_pipeline(const std::string &pipeline, app_commands::Output &out)
{
    auto stages = split_unquoted(pipeline, '|');
    if (stages.size() == 1) {
        return run_simple(stages[0], out);
    }

    app_commands::StringOutput stage_out;
    int rc = run_simple(stages[0], stage_out);
    std::string data = stage_out.str();
    for (size_t i = 1; i < stages.size(); ++i) {
        app_commands::StringOutput filtered;
        rc = apply_pipe_filter(stages[i], data, filtered);
        data = filtered.str();
    }
    out.write(data.c_str());
    return rc;
}

static int run_condition_chain(const std::string &line, app_commands::Output &out)
{
    int last_rc = 0;
    std::string cur;
    enum class Op { ALWAYS, AND, OR } next_op = Op::ALWAYS;
    bool in_single = false;
    bool in_double = false;

    auto flush = [&](Op op) {
        std::string cmd = trim(cur);
        cur.clear();
        if (cmd.empty()) {
            return last_rc;
        }
        bool should_run = op == Op::ALWAYS || (op == Op::AND && last_rc == 0) || (op == Op::OR && last_rc != 0);
        if (should_run) {
            last_rc = run_pipeline(cmd, out);
        }
        return last_rc;
    };

    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '\'' && !in_double) in_single = !in_single;
        if (c == '"' && !in_single) in_double = !in_double;
        if (!in_single && !in_double && i + 1 < line.size() && line[i] == '&' && line[i + 1] == '&') {
            flush(next_op);
            next_op = Op::AND;
            ++i;
        } else if (!in_single && !in_double && i + 1 < line.size() && line[i] == '|' && line[i + 1] == '|') {
            flush(next_op);
            next_op = Op::OR;
            ++i;
        } else {
            cur.push_back(c);
        }
    }
    flush(next_op);
    return last_rc;
}

int run_line(const char *line, app_commands::Output &out)
{
    if (!line) {
        return 1;
    }
    int rc = 0;
    for (const auto &segment : split_unquoted(line, ';')) {
        if (!segment.empty()) {
            rc = run_condition_chain(segment, out);
        }
    }
    return rc;
}

} // namespace app_shell
