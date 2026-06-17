#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "esp_err.h"

namespace app_fs {

static constexpr const char *BASE_PATH = "/littlefs";
static constexpr const char *PARTITION_LABEL = "storage";

struct Entry {
    std::string name;
    std::string path;
    bool is_dir;
    size_t size;
};

struct Status {
    bool mounted;
    size_t total;
    size_t used;
};

struct FileStat {
    bool exists;
    bool is_dir;
    size_t size;
};

esp_err_t init();
Status get_status();
bool is_mounted();

std::string normalize_path(const char *user_path, const char *cwd = BASE_PATH);
const char *display_path(const std::string &path);
bool is_safe_path(const std::string &path);

esp_err_t stat_path(const char *path, FileStat &out);
bool exists(const char *path);
esp_err_t list_dir(const char *path, std::vector<Entry> &entries);
esp_err_t mkdir_path(const char *path);
esp_err_t remove_path(const char *path, bool recursive = false);
esp_err_t rename_path(const char *old_path, const char *new_path, bool overwrite = false);
esp_err_t copy_file(const char *src_path, const char *dst_path, bool overwrite = false);
esp_err_t read_text_file(const char *path, size_t max_bytes, std::string &content, bool &truncated);
esp_err_t write_upload_stream(FILE *src, const char *dst_path, bool overwrite);

} // namespace app_fs
