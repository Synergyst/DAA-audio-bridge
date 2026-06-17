#include "app_fs.hpp"

#include <cerrno>
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/unistd.h>

#include "esp_check.h"
#include "esp_littlefs.h"
#include "esp_log.h"

namespace app_fs {

static const char *TAG = "app_fs";
static bool s_mounted = false;
static size_t s_total = 0;
static size_t s_used = 0;

static bool starts_with(const std::string &s, const char *prefix)
{
    return s.rfind(prefix, 0) == 0;
}

esp_err_t init()
{
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = BASE_PATH;
    conf.partition_label = PARTITION_LABEL;
    conf.format_if_mount_failed = true;
    conf.dont_mount = false;

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LittleFS mount failed on partition '%s': %s", PARTITION_LABEL, esp_err_to_name(err));
        s_mounted = false;
        return err;
    }

    err = esp_littlefs_info(PARTITION_LABEL, &s_total, &s_used);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "LittleFS mounted: total=%u used=%u", static_cast<unsigned>(s_total), static_cast<unsigned>(s_used));
    }
    s_mounted = true;
    return ESP_OK;
}

Status get_status()
{
    if (s_mounted) {
        esp_littlefs_info(PARTITION_LABEL, &s_total, &s_used);
    }
    return Status{.mounted = s_mounted, .total = s_total, .used = s_used};
}

bool is_mounted()
{
    return s_mounted;
}

std::string normalize_path(const char *user_path, const char *cwd)
{
    if (cwd == nullptr || cwd[0] == '\0') {
        cwd = BASE_PATH;
    }
    if (user_path == nullptr || user_path[0] == '\0') {
        user_path = cwd;
    }

    std::string raw(user_path);
    std::string full;
    if (!raw.empty() && raw[0] == '/') {
        if (starts_with(raw, BASE_PATH)) {
            full = raw;
        } else {
            full = std::string(BASE_PATH) + raw;
        }
    } else {
        full = cwd;
        if (!full.empty() && full.back() != '/') {
            full += '/';
        }
        full += raw;
    }

    std::string rel = full;
    if (starts_with(rel, BASE_PATH)) {
        rel.erase(0, strlen(BASE_PATH));
    }

    std::string out = BASE_PATH;
    size_t pos = 0;
    while (pos < rel.size()) {
        while (pos < rel.size() && rel[pos] == '/') {
            ++pos;
        }
        size_t next = rel.find('/', pos);
        std::string part = rel.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (part.empty() || part == ".") {
        } else if (part == "..") {
            if (out.size() > strlen(BASE_PATH)) {
                size_t slash = out.find_last_of('/');
                out.erase(slash <= strlen(BASE_PATH) ? strlen(BASE_PATH) : slash);
            }
        } else {
            if (out.back() != '/') {
                out += '/';
            }
            out += part;
        }
        if (next == std::string::npos) {
            break;
        }
        pos = next + 1;
    }

    return out;
}

const char *display_path(const std::string &path)
{
    if (path == BASE_PATH) {
        return "/";
    }
    if (starts_with(path, BASE_PATH)) {
        return path.c_str() + strlen(BASE_PATH);
    }
    return path.c_str();
}

bool is_safe_path(const std::string &path)
{
    return path == BASE_PATH || starts_with(path, (std::string(BASE_PATH) + "/").c_str());
}

esp_err_t stat_path(const char *path_arg, FileStat &out)
{
    std::string path = normalize_path(path_arg);
    if (!is_safe_path(path)) {
        return ESP_ERR_INVALID_ARG;
    }
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) {
        out = FileStat{.exists = false, .is_dir = false, .size = 0};
        return ESP_ERR_NOT_FOUND;
    }
    out = FileStat{.exists = true, .is_dir = S_ISDIR(st.st_mode), .size = static_cast<size_t>(st.st_size)};
    return ESP_OK;
}

bool exists(const char *path)
{
    FileStat st = {};
    return stat_path(path, st) == ESP_OK && st.exists;
}

esp_err_t list_dir(const char *path_arg, std::vector<Entry> &entries)
{
    entries.clear();
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    std::string path = normalize_path(path_arg);
    if (!is_safe_path(path)) {
        return ESP_ERR_INVALID_ARG;
    }

    DIR *dir = opendir(path.c_str());
    if (!dir) {
        return ESP_FAIL;
    }

    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        std::string child = path;
        if (child.back() != '/') {
            child += '/';
        }
        child += entry->d_name;
        struct stat st = {};
        stat(child.c_str(), &st);
        entries.push_back(Entry{.name = entry->d_name, .path = display_path(child), .is_dir = S_ISDIR(st.st_mode), .size = static_cast<size_t>(st.st_size)});
    }
    closedir(dir);
    return ESP_OK;
}

esp_err_t mkdir_path(const char *path_arg)
{
    std::string path = normalize_path(path_arg);
    if (!is_safe_path(path) || path == BASE_PATH) {
        return ESP_ERR_INVALID_ARG;
    }
    return mkdir(path.c_str(), 0755) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t remove_recursive_internal(const std::string &path)
{
    DIR *dir = opendir(path.c_str());
    if (!dir) {
        return ESP_FAIL;
    }
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        std::string child = path;
        if (child.back() != '/') {
            child += '/';
        }
        child += entry->d_name;
        struct stat st = {};
        if (stat(child.c_str(), &st) != 0) {
            closedir(dir);
            return ESP_FAIL;
        }
        esp_err_t err = S_ISDIR(st.st_mode) ? remove_recursive_internal(child) : (unlink(child.c_str()) == 0 ? ESP_OK : ESP_FAIL);
        if (err != ESP_OK) {
            closedir(dir);
            return err;
        }
    }
    closedir(dir);
    return rmdir(path.c_str()) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t remove_path(const char *path_arg, bool recursive)
{
    std::string path = normalize_path(path_arg);
    if (!is_safe_path(path) || path == BASE_PATH) {
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (S_ISDIR(st.st_mode)) {
        return recursive ? remove_recursive_internal(path) : (rmdir(path.c_str()) == 0 ? ESP_OK : ESP_FAIL);
    }
    return unlink(path.c_str()) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t rename_path(const char *old_arg, const char *new_arg, bool overwrite)
{
    std::string old_path = normalize_path(old_arg);
    std::string new_path = normalize_path(new_arg);
    if (!is_safe_path(old_path) || !is_safe_path(new_path) || old_path == BASE_PATH || new_path == BASE_PATH) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!overwrite && exists(new_path.c_str())) {
        return ESP_ERR_INVALID_STATE;
    }
    if (overwrite && exists(new_path.c_str())) {
        ESP_RETURN_ON_ERROR(remove_path(new_path.c_str(), true), TAG, "remove overwrite target failed");
    }
    return rename(old_path.c_str(), new_path.c_str()) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t copy_file(const char *src_arg, const char *dst_arg, bool overwrite)
{
    std::string src = normalize_path(src_arg);
    std::string dst = normalize_path(dst_arg);
    if (!is_safe_path(src) || !is_safe_path(dst) || dst == BASE_PATH) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!overwrite && exists(dst.c_str())) {
        return ESP_ERR_INVALID_STATE;
    }
    FILE *in = fopen(src.c_str(), "rb");
    if (!in) {
        return ESP_ERR_NOT_FOUND;
    }
    std::string tmp = dst + ".uploading";
    FILE *out = fopen(tmp.c_str(), "wb");
    if (!out) {
        fclose(in);
        return ESP_FAIL;
    }
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(out);
            fclose(in);
            unlink(tmp.c_str());
            return ESP_FAIL;
        }
    }
    fclose(out);
    fclose(in);
    if (overwrite && exists(dst.c_str())) {
        remove_path(dst.c_str(), true);
    }
    return rename(tmp.c_str(), dst.c_str()) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t read_text_file(const char *path_arg, size_t max_bytes, std::string &content, bool &truncated)
{
    content.clear();
    truncated = false;
    std::string path = normalize_path(path_arg);
    if (!is_safe_path(path)) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    char buf[256];
    while (content.size() < max_bytes) {
        size_t want = std::min(sizeof(buf), max_bytes - content.size());
        size_t n = fread(buf, 1, want, f);
        if (n == 0) {
            break;
        }
        content.append(buf, n);
    }
    truncated = !feof(f);
    fclose(f);
    return ESP_OK;
}

esp_err_t write_upload_stream(FILE *src, const char *dst_arg, bool overwrite)
{
    if (!src) {
        return ESP_ERR_INVALID_ARG;
    }
    std::string dst = normalize_path(dst_arg);
    if (!is_safe_path(dst) || dst == BASE_PATH) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!overwrite && exists(dst.c_str())) {
        return ESP_ERR_INVALID_STATE;
    }
    std::string tmp = dst + ".uploading";
    FILE *out = fopen(tmp.c_str(), "wb");
    if (!out) {
        return ESP_FAIL;
    }
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(out);
            unlink(tmp.c_str());
            return ESP_FAIL;
        }
    }
    fclose(out);
    if (overwrite && exists(dst.c_str())) {
        remove_path(dst.c_str(), true);
    }
    return rename(tmp.c_str(), dst.c_str()) == 0 ? ESP_OK : ESP_FAIL;
}

} // namespace app_fs
