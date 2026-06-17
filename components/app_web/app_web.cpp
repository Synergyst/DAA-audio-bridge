#include "app_web.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <vector>

#include "app_audio.hpp"
#include "app_audio_graph.hpp"
#include "app_audio_io.hpp"
#include "app_commands.hpp"
#include "app_fs.hpp"
#include "app_net.hpp"
#include "app_shell.hpp"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace app_web {

static const char *TAG = "app_web";
static httpd_handle_t s_httpd = nullptr;

struct HttpConfig {
    std::string docroot = "/";
    std::string index = "index.html";
    bool directory_browsing = false;
};

static HttpConfig s_http_config;

static bool starts_with(const std::string &s, const char *prefix)
{
    return s.rfind(prefix, 0) == 0;
}

static std::string html_escape(const char *s)
{
    std::string out;
    for (; s && *s; ++s) {
        switch (*s) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += *s; break;
        }
    }
    return out;
}

static std::string json_escape(const char *s)
{
    std::string out;
    for (; s && *s; ++s) {
        switch (*s) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += *s; break;
        }
    }
    return out;
}

static std::string url_decode(const char *src)
{
    std::string out;
    if (!src) {
        return out;
    }
    for (const char *p = src; *p; ++p) {
        if (*p == '%' && std::isxdigit(static_cast<unsigned char>(p[1])) && std::isxdigit(static_cast<unsigned char>(p[2]))) {
            char hex[3] = {p[1], p[2], 0};
            out.push_back(static_cast<char>(strtol(hex, nullptr, 16)));
            p += 2;
        } else if (*p == '+') {
            out.push_back(' ');
        } else {
            out.push_back(*p);
        }
    }
    return out;
}

static std::string get_query_param(httpd_req_t *req, const char *key)
{
    size_t len = httpd_req_get_url_query_len(req) + 1;
    if (len <= 1) {
        return {};
    }
    std::string query(len, '\0');
    if (httpd_req_get_url_query_str(req, query.data(), len) != ESP_OK) {
        return {};
    }
    char value[256] = {};
    if (httpd_query_key_value(query.c_str(), key, value, sizeof(value)) != ESP_OK) {
        return {};
    }
    return url_decode(value);
}

static bool query_bool(httpd_req_t *req, const char *key, bool fallback = false)
{
    std::string value = get_query_param(req, key);
    if (value.empty()) {
        return fallback;
    }
    return value == "1" || value == "true" || value == "yes" || value == "on";
}

static std::string read_body(httpd_req_t *req, size_t max_len = 4096)
{
    size_t len = std::min(static_cast<size_t>(req->content_len), max_len);
    std::string body(len, '\0');
    size_t offset = 0;
    while (offset < len) {
        int n = httpd_req_recv(req, body.data() + offset, len - offset);
        if (n <= 0) {
            body.resize(offset);
            return body;
        }
        offset += static_cast<size_t>(n);
    }
    return body;
}

static std::string body_value(const std::string &body, const char *key)
{
    std::string quoted_key = std::string("\"") + key + "\"";
    size_t pos = body.find(quoted_key);
    if (pos != std::string::npos) {
        pos = body.find(':', pos);
        if (pos == std::string::npos) {
            return {};
        }
        ++pos;
        while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) {
            ++pos;
        }
        if (pos < body.size() && body[pos] == '"') {
            ++pos;
            std::string out;
            while (pos < body.size() && body[pos] != '"') {
                if (body[pos] == '\\' && pos + 1 < body.size()) {
                    ++pos;
                }
                out.push_back(body[pos++]);
            }
            return out;
        }
        size_t end = pos;
        while (end < body.size() && body[end] != ',' && body[end] != '}') {
            ++end;
        }
        return body.substr(pos, end - pos);
    }

    std::string form_key = std::string(key) + "=";
    pos = body.find(form_key);
    if (pos == std::string::npos) {
        return {};
    }
    pos += form_key.size();
    size_t end = body.find('&', pos);
    return url_decode(body.substr(pos, end == std::string::npos ? std::string::npos : end - pos).c_str());
}

static bool body_bool(const std::string &body, const char *key, bool fallback = false)
{
    std::string value = body_value(body, key);
    if (value.empty()) {
        return fallback;
    }
    return value == "1" || value == "true" || value == "yes" || value == "on";
}

static esp_err_t send_json(httpd_req_t *req, const std::string &json)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.size());
}

static esp_err_t send_error_json(httpd_req_t *req, esp_err_t err, const char *message)
{
    httpd_resp_set_status(req, "400 Bad Request");
    std::string json = "{\"ok\":false,\"error\":\"" + std::string(esp_err_to_name(err)) + "\",\"message\":\"" + json_escape(message ? message : "") + "\"}";
    return send_json(req, json);
}

static esp_err_t redirect(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_sendstr(req, "Redirecting");
}

static const char *mime_type(const std::string &path)
{
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return "application/octet-stream";
    }
    std::string ext = path.substr(dot + 1);
    if (ext == "html" || ext == "htm") return "text/html";
    if (ext == "css") return "text/css";
    if (ext == "js") return "application/javascript";
    if (ext == "json") return "application/json";
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "txt" || ext == "log") return "text/plain";
    if (ext == "wasm") return "application/wasm";
    return "application/octet-stream";
}

static std::string http_path_to_fs(const char *uri)
{
    std::string clean = uri ? uri : "/";
    size_t q = clean.find('?');
    if (q != std::string::npos) {
        clean.resize(q);
    }
    clean = url_decode(clean.c_str());

    std::string rel = clean;
    if (rel == "/") {
        rel = "/" + s_http_config.index;
    }

    std::string combined = s_http_config.docroot;
    if (combined.empty() || combined[0] != '/') {
        combined = "/" + combined;
    }
    if (!combined.empty() && combined.back() == '/') {
        combined.pop_back();
    }
    combined += rel;
    return app_fs::normalize_path(combined.c_str());
}

static esp_err_t send_file(httpd_req_t *req, const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    httpd_resp_set_type(req, mime_type(path));
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t builtin_get(httpd_req_t *req)
{
    auto net = app_net::get_status();
    auto fs = app_fs::get_status();
    httpd_resp_set_type(req, "text/html");
    std::string page = "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
                       "<title>ESP32-P4 Builtin Recovery</title><style>"
                       "body{margin:0;background:radial-gradient(circle at 80% 10%,#064d4055,transparent 40%),#05070f;color:#e8edf2;font-family:system-ui,sans-serif}"
                       ".wrap{max-width:900px;margin:6vh auto;padding:18px}.card{background:#15171d;border:1px solid #2b3038;border-radius:16px;padding:18px;box-shadow:0 0 60px #00ffc822}"
                       "a,button{background:#2d3340;color:white;border:0;border-radius:9px;padding:10px 14px;text-decoration:none;margin:4px;display:inline-block}.ok{color:#21d07a}.warn{color:#f2bf49}"
                       "pre{background:#000;color:#72ff72;text-shadow:0 0 5px #2cff2c88;border-radius:10px;padding:14px;min-height:180px;white-space:pre-wrap}"
                       "input{background:#07090d;color:#e8edf2;border:1px solid #333;border-radius:8px;padding:10px;width:70%}"
                       "</style></head><body><div class='wrap'><div class='card'><h1>ESP32-P4 Builtin Recovery</h1>";
    page += "<p>Ethernet: <span class='" + std::string(net.got_ip ? "ok" : "warn") + "'>" + net.ip + "</span></p>";
    page += "<p>LittleFS: " + std::string(fs.mounted ? "<span class='ok'>mounted</span>" : "<span class='warn'>not mounted</span>") + " used=" + std::to_string(fs.used) + " total=" + std::to_string(fs.total) + "</p>";
    page += "<p><a href='/file-manager'>File Manager</a><a href='/api/status'>Status JSON</a></p>"
            "<h2>WebSocket Terminal</h2><pre id='term'>terminal initializing...</pre>"
            "<input id='cmd' placeholder='command' onkeydown='if(event.key===\"Enter\")run()'><button onclick='run()'>Run</button><button onclick='term.textContent=\"\"'>Clear</button>"
            "<script>const term=document.getElementById('term');let ws=null;function log(s){term.textContent+=s;term.scrollTop=term.scrollHeight;}function connect(){try{ws=new WebSocket((location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws/terminal');ws.onopen=()=>{term.textContent='WebSocket terminal ready. Try: ls / | grep html\\n';};ws.onmessage=e=>{try{let m=JSON.parse(e.data);if(m.type==='output')log(m.data);else if(m.type==='exit')log('\\n[exit '+m.code+']\\n');else log(e.data+'\\n');}catch(_){log(e.data+'\\n');}};ws.onclose=()=>log('\\n[websocket closed; POST fallback will be used]\\n');}catch(e){log('POST fallback ready\\n');}}async function run(){let c=document.getElementById('cmd').value;log('\\n$ '+c+'\\n');if(ws&&ws.readyState===1){ws.send(JSON.stringify({type:'cmd',line:c}));}else{let r=await fetch('/api/terminal/run',{method:'POST',body:c});log(await r.text());}}connect();</script>"
            "</div></div></body></html>";
    return httpd_resp_send(req, page.c_str(), page.size());
}

static esp_err_t api_status_get(httpd_req_t *req)
{
    auto net = app_net::get_status();
    auto fs = app_fs::get_status();
    int64_t uptime_ms = esp_timer_get_time() / 1000;
    std::string json = "{\"ok\":true,\"ip\":\"" + json_escape(net.ip) + "\",\"mac\":\"" + json_escape(net.mac) +
                       "\",\"link_up\":" + (net.link_up ? "true" : "false") + ",\"got_ip\":" + (net.got_ip ? "true" : "false") +
                       ",\"netmask\":\"" + json_escape(net.netmask) + "\",\"gateway\":\"" + json_escape(net.gateway) +
                       "\",\"fs_mounted\":" + (fs.mounted ? "true" : "false") + ",\"fs_total\":" + std::to_string(fs.total) +
                       ",\"fs_used\":" + std::to_string(fs.used) + ",\"uptime_ms\":" + std::to_string(uptime_ms) + "}";
    return send_json(req, json);
}

static std::string extract_ws_command(const std::string &payload)
{
    std::string line = body_value(payload, "line");
    if (!line.empty()) {
        return line;
    }
    line = body_value(payload, "cmd");
    if (!line.empty()) {
        return line;
    }
    return payload;
}

static esp_err_t terminal_run_post(httpd_req_t *req)
{
    std::string body = read_body(req, 4096);
    app_commands::StringOutput out;
    app_shell::run_line(body.c_str(), out);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, out.str().c_str(), out.str().size());
}

#if CONFIG_HTTPD_WS_SUPPORT
static esp_err_t ws_send_text(httpd_req_t *req, const std::string &text)
{
    httpd_ws_frame_t ws_pkt = {};
    ws_pkt.final = true;
    ws_pkt.fragmented = false;
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;
    ws_pkt.payload = reinterpret_cast<uint8_t *>(const_cast<char *>(text.c_str()));
    ws_pkt.len = text.size();
    return httpd_ws_send_frame(req, &ws_pkt);
}

static esp_err_t terminal_ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        return ESP_OK;
    }

    httpd_ws_frame_t ws_pkt = {};
    esp_err_t err = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (err != ESP_OK) {
        return err;
    }

    if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
        return ESP_OK;
    }
    if (ws_pkt.type == HTTPD_WS_TYPE_PING) {
        httpd_ws_frame_t pong = {};
        pong.final = true;
        pong.fragmented = false;
        pong.type = HTTPD_WS_TYPE_PONG;
        return httpd_ws_send_frame(req, &pong);
    }
    if (ws_pkt.type != HTTPD_WS_TYPE_TEXT && ws_pkt.type != HTTPD_WS_TYPE_BINARY) {
        return ESP_OK;
    }

    if (ws_pkt.len > 4096) {
        return ws_send_text(req, "{\"type\":\"error\",\"message\":\"command too large\"}");
    }

    std::unique_ptr<uint8_t[]> payload(new uint8_t[ws_pkt.len + 1]);
    ws_pkt.payload = payload.get();
    err = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (err != ESP_OK) {
        return err;
    }
    payload[ws_pkt.len] = 0;

    std::string command = extract_ws_command(reinterpret_cast<const char *>(payload.get()));
    app_commands::StringOutput out;
    int rc = app_shell::run_line(command.c_str(), out);

    std::string response = "{\"type\":\"output\",\"data\":\"" + json_escape(out.str().c_str()) + "\"}";
    ESP_RETURN_ON_ERROR(ws_send_text(req, response), TAG, "ws output send failed");
    response = "{\"type\":\"exit\",\"code\":" + std::to_string(rc) + "}";
    return ws_send_text(req, response);
}
#endif

static esp_err_t api_fs_status_get(httpd_req_t *req)
{
    auto fs = app_fs::get_status();
    std::string json = "{\"ok\":true,\"mounted\":" + std::string(fs.mounted ? "true" : "false") +
                       ",\"total\":" + std::to_string(fs.total) + ",\"used\":" + std::to_string(fs.used) +
                       ",\"free\":" + std::to_string(fs.total > fs.used ? fs.total - fs.used : 0) + "}";
    return send_json(req, json);
}

static esp_err_t api_fs_list_get(httpd_req_t *req)
{
    std::string path = get_query_param(req, "path");
    if (path.empty()) {
        path = get_query_param(req, "dir");
    }
    if (path.empty()) {
        path = "/";
    }
    std::vector<app_fs::Entry> entries;
    esp_err_t err = app_fs::list_dir(path.c_str(), entries);
    if (err != ESP_OK) {
        return send_error_json(req, err, "list failed");
    }
    std::string json = "{\"ok\":true,\"path\":\"" + json_escape(path.c_str()) + "\",\"entries\":[";
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i) json += ",";
        json += "{\"name\":\"" + json_escape(entries[i].name.c_str()) + "\",\"path\":\"" + json_escape(entries[i].path.c_str()) +
                "\",\"is_dir\":" + (entries[i].is_dir ? "true" : "false") + ",\"size\":" + std::to_string(entries[i].size) + "}";
    }
    json += "]}";
    return send_json(req, json);
}

static esp_err_t api_fs_stat_get(httpd_req_t *req)
{
    std::string path = get_query_param(req, "path");
    app_fs::FileStat st = {};
    esp_err_t err = app_fs::stat_path(path.c_str(), st);
    if (err != ESP_OK) {
        return send_error_json(req, err, "stat failed");
    }
    std::string json = "{\"ok\":true,\"path\":\"" + json_escape(path.c_str()) + "\",\"exists\":" + (st.exists ? "true" : "false") +
                       ",\"is_dir\":" + (st.is_dir ? "true" : "false") + ",\"size\":" + std::to_string(st.size) + "}";
    return send_json(req, json);
}

static esp_err_t api_fs_read_get(httpd_req_t *req)
{
    std::string path = get_query_param(req, "path");
    std::string max_s = get_query_param(req, "max");
    size_t max = max_s.empty() ? 4096 : static_cast<size_t>(strtoul(max_s.c_str(), nullptr, 10));
    max = std::min<size_t>(max, 32768);
    std::string content;
    bool truncated = false;
    esp_err_t err = app_fs::read_text_file(path.c_str(), max, content, truncated);
    if (err != ESP_OK) {
        return send_error_json(req, err, "read failed");
    }
    std::string json = "{\"ok\":true,\"path\":\"" + json_escape(path.c_str()) + "\",\"truncated\":" + (truncated ? "true" : "false") +
                       ",\"content\":\"" + json_escape(content.c_str()) + "\"}";
    return send_json(req, json);
}

static esp_err_t api_fs_download_get(httpd_req_t *req)
{
    std::string path = get_query_param(req, "path");
    if (path.empty()) {
        path = get_query_param(req, "name");
    }
    std::string fs_path = app_fs::normalize_path(path.c_str());
    return send_file(req, fs_path);
}

static esp_err_t api_fs_mkdir_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string path = get_query_param(req, "path");
    if (path.empty()) path = body_value(body, "path");
    esp_err_t err = app_fs::mkdir_path(path.c_str());
    if (err != ESP_OK) return send_error_json(req, err, "mkdir failed");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_fs_rename_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string old_path = get_query_param(req, "old");
    std::string new_path = get_query_param(req, "new");
    if (old_path.empty()) old_path = body_value(body, "old");
    if (new_path.empty()) new_path = body_value(body, "new");
    bool overwrite = query_bool(req, "overwrite", body_bool(body, "overwrite", false));
    esp_err_t err = app_fs::rename_path(old_path.c_str(), new_path.c_str(), overwrite);
    if (err != ESP_OK) return send_error_json(req, err, "rename failed");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_fs_copy_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string src = get_query_param(req, "src");
    std::string dst = get_query_param(req, "dst");
    if (src.empty()) src = body_value(body, "src");
    if (dst.empty()) dst = body_value(body, "dst");
    bool overwrite = query_bool(req, "overwrite", body_bool(body, "overwrite", false));
    esp_err_t err = app_fs::copy_file(src.c_str(), dst.c_str(), overwrite);
    if (err != ESP_OK) return send_error_json(req, err, "copy failed");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_fs_delete_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string path = get_query_param(req, "path");
    if (path.empty()) path = get_query_param(req, "name");
    if (path.empty()) path = body_value(body, "path");
    bool recursive = query_bool(req, "recursive", body_bool(body, "recursive", false));
    esp_err_t err = app_fs::remove_path(path.c_str(), recursive);
    if (err != ESP_OK) return send_error_json(req, err, "delete failed");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_fs_upload_post(httpd_req_t *req)
{
    std::string path = get_query_param(req, "path");
    if (path.empty()) path = get_query_param(req, "name");
    if (path.empty()) path = "/upload.bin";
    bool overwrite = query_bool(req, "overwrite", false);
    std::string dst = app_fs::normalize_path(path.c_str());
    if (!overwrite && app_fs::exists(dst.c_str())) {
        return send_error_json(req, ESP_ERR_INVALID_STATE, "target exists");
    }

    std::string tmp = dst + ".uploading";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) {
        return send_error_json(req, ESP_FAIL, "failed to open temp file");
    }

    int remaining = req->content_len;
    char buf[1024];
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, std::min<int>(remaining, sizeof(buf)));
        if (n <= 0) {
            fclose(f);
            unlink(tmp.c_str());
            return ESP_FAIL;
        }
        if (fwrite(buf, 1, n, f) != static_cast<size_t>(n)) {
            fclose(f);
            unlink(tmp.c_str());
            return send_error_json(req, ESP_FAIL, "write failed");
        }
        remaining -= n;
    }
    fclose(f);

    if (overwrite && app_fs::exists(dst.c_str())) {
        app_fs::remove_path(dst.c_str(), true);
    }
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        unlink(tmp.c_str());
        return send_error_json(req, ESP_FAIL, "commit failed");
    }
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_audio_status_get(httpd_req_t *req)
{
    auto st = app_audio_io::status();
    std::string json = "{\"ok\":true,\"configured\":" + std::string(st.configured ? "true" : "false") + ",\"running\":" + (st.running ? "true" : "false") + ",\"dac_count\":" + std::to_string(st.dac_count) + ",\"adc_count\":" + std::to_string(st.adc_count) + ",\"sample_rate\":" + std::to_string(st.sample_rate) + "}";
    return send_json(req, json);
}

static esp_err_t api_audio_config_default_post(httpd_req_t *req)
{
    (void)req;
    auto cfg = app_audio::default_mcp_config();
    esp_err_t err = app_audio::configure_mcp(cfg);
    if (err != ESP_OK) return send_error_json(req, err, "audio default config failed");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t api_audio_ports_get(httpd_req_t *req)
{
    app_audio_graph::PortInfo ports[32];
    size_t count = app_audio_graph::list_ports(ports, 32);
    std::string json = "{\"ok\":true,\"ports\":[";
    for (size_t i = 0; i < count && i < 32; ++i) {
        if (i) json += ",";
        json += "{\"name\":\"" + json_escape(ports[i].name) + "\",\"direction\":\"" + app_audio_graph::direction_name(ports[i].direction) + "\",\"enabled\":" + (ports[i].enabled ? "true" : "false") + "}";
    }
    json += "]}";
    return send_json(req, json);
}

static esp_err_t api_audio_routes_get(httpd_req_t *req)
{
    app_audio_graph::RouteInfo routes[64];
    size_t count = app_audio_graph::list_routes(routes, 64);
    std::string json = "{\"ok\":true,\"routes\":[";
    for (size_t i = 0; i < count && i < 64; ++i) {
        if (i) json += ",";
        json += "{\"source\":\"" + json_escape(routes[i].source) + "\",\"sink\":\"" + json_escape(routes[i].sink) + "\",\"enabled\":" + (routes[i].enabled ? "true" : "false") + "}";
    }
    json += "]}";
    return send_json(req, json);
}

static esp_err_t api_audio_config_get(httpd_req_t *req)
{
    char a[512], b[256], c[128], d[128], e[128];
    app_audio_io::mcp_config_text(a, sizeof(a));
    app_audio_io::ch1817_config_text(b, sizeof(b));
    app_audio_io::dtmf_config_text(c, sizeof(c));
    app_audio_io::tone_config_text(d, sizeof(d));
    app_audio_io::recorder_config_text(e, sizeof(e));
    std::string json = "{\"ok\":true,\"mcp\":\"" + json_escape(a) + "\",\"ch1817\":\"" + json_escape(b) + "\",\"dtmf\":\"" + json_escape(c) + "\",\"tone\":\"" + json_escape(d) + "\",\"recorder\":\"" + json_escape(e) + "\"}";
    return send_json(req, json);
}

static esp_err_t api_audio_config_set_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string section = get_query_param(req, "section");
    if (section.empty()) section = body_value(body, "section");
    if (section == "dtmf") {
        app_audio_io::DtmfConfig cfg = app_audio_io::dtmf_config();
        std::string v;
        v = body_value(body, "tone_ms"); if (!v.empty()) cfg.tone_ms = strtoul(v.c_str(), nullptr, 10);
        v = body_value(body, "pause_ms"); if (!v.empty()) cfg.pause_ms = strtoul(v.c_str(), nullptr, 10);
        v = body_value(body, "amplitude"); if (!v.empty()) cfg.amplitude = strtoul(v.c_str(), nullptr, 10);
        return app_audio_io::configure_dtmf(cfg) == ESP_OK ? send_json(req, "{\"ok\":true}") : send_error_json(req, ESP_FAIL, "dtmf config failed");
    }
    if (section == "tone") {
        app_audio_io::ToneConfig cfg = app_audio_io::tone_config();
        std::string v;
        v = body_value(body, "frequency_hz"); if (!v.empty()) cfg.frequency_hz = strtoul(v.c_str(), nullptr, 10);
        v = body_value(body, "duration_ms"); if (!v.empty()) cfg.duration_ms = strtoul(v.c_str(), nullptr, 10);
        v = body_value(body, "amplitude"); if (!v.empty()) cfg.amplitude = strtoul(v.c_str(), nullptr, 10);
        return app_audio_io::configure_tone(cfg) == ESP_OK ? send_json(req, "{\"ok\":true}") : send_error_json(req, ESP_FAIL, "tone config failed");
    }
    if (section == "recorder") {
        app_audio_io::RecorderConfig cfg = app_audio_io::recorder_config();
        std::string v;
        v = body_value(body, "duration_ms"); if (!v.empty()) cfg.duration_ms = strtoul(v.c_str(), nullptr, 10);
        v = body_value(body, "path"); if (!v.empty()) strlcpy(cfg.default_path, v.c_str(), sizeof(cfg.default_path));
        return app_audio_io::configure_recorder(cfg) == ESP_OK ? send_json(req, "{\"ok\":true}") : send_error_json(req, ESP_FAIL, "recorder config failed");
    }
    return send_error_json(req, ESP_ERR_INVALID_ARG, "unknown config section");
}

static esp_err_t api_selftest_get(httpd_req_t *req)
{
    app_commands::StringOutput out;
    const char *argv[] = {"selftest", "status"};
    app_commands::run_command(out, 2, const_cast<char **>(argv));
    std::string json = "{\"ok\":true,\"selftest\":\"" + json_escape(out.str().c_str()) + "\"}";
    return send_json(req, json);
}

static esp_err_t api_httpd_config_get(httpd_req_t *req)
{
    std::string json = "{\"ok\":true,\"docroot\":\"" + json_escape(s_http_config.docroot.c_str()) + "\",\"index\":\"" +
                       json_escape(s_http_config.index.c_str()) + "\",\"directory_browsing\":" + (s_http_config.directory_browsing ? "true" : "false") + "}";
    return send_json(req, json);
}

static esp_err_t api_httpd_config_post(httpd_req_t *req)
{
    std::string body = read_body(req);
    std::string docroot = get_query_param(req, "docroot");
    std::string index = get_query_param(req, "index");
    if (docroot.empty()) docroot = body_value(body, "docroot");
    if (index.empty()) index = body_value(body, "index");
    if (!docroot.empty()) s_http_config.docroot = docroot;
    if (!index.empty()) s_http_config.index = index;
    s_http_config.directory_browsing = query_bool(req, "directory_browsing", body_bool(body, "directory_browsing", s_http_config.directory_browsing));
    return api_httpd_config_get(req);
}

static esp_err_t file_manager_get(httpd_req_t *req)
{
    if (!app_fs::is_mounted()) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LittleFS not mounted");
    }
    std::string dir_arg = get_query_param(req, "dir");
    std::string dir_path = app_fs::normalize_path(dir_arg.empty() ? "/" : dir_arg.c_str());
    std::vector<app_fs::Entry> entries;
    app_fs::list_dir(dir_path.c_str(), entries);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'><title>File Manager</title>"
                                  "<style>body{background:#05070f;color:#e8edf2;font-family:system-ui,sans-serif}.card{max-width:1000px;margin:5vh auto;background:#15171d;border:1px solid #2b3038;border-radius:16px;padding:18px}a,button{color:white;background:#2d3340;border:0;border-radius:8px;padding:8px 10px;margin:2px;text-decoration:none}td{padding:8px;border-bottom:1px solid #2b3038}input{background:#07090d;color:#eee;border:1px solid #333;border-radius:8px;padding:8px}</style></head><body><div class='card'>");
    std::string header = "<h1>Built-in LittleFS File Manager</h1><p><a href='/builtin'>Builtin</a><a href='/'>Static Root</a></p><p>Directory: " + html_escape(app_fs::display_path(dir_path)) + "</p>";
    httpd_resp_sendstr_chunk(req, header.c_str());
    httpd_resp_sendstr_chunk(req, "<p>Upload raw body endpoint: <code>POST /api/fs/upload?path=/name&overwrite=1</code></p><table><tr><th>Name</th><th>Size</th><th>Actions</th></tr>");
    for (const auto &entry : entries) {
        std::string line = "<tr><td>";
        line += entry.is_dir ? "[DIR] " : "[FILE] ";
        line += html_escape(entry.name.c_str());
        line += "</td><td>" + std::to_string(entry.size) + "</td><td>";
        if (entry.is_dir) {
            line += "<a href='/file-manager?dir=" + html_escape(entry.path.c_str()) + "'>open</a>";
        } else {
            line += "<a href='/api/fs/download?path=" + html_escape(entry.path.c_str()) + "'>download</a>";
            line += "<a href='/api/fs/read?path=" + html_escape(entry.path.c_str()) + "'>view-json</a>";
        }
        line += "<a href='/delete?name=" + html_escape(entry.path.c_str()) + "' onclick='return confirm(\"Delete? Recursive directories require API recursive=true.\")'>delete</a></td></tr>";
        httpd_resp_sendstr_chunk(req, line.c_str());
    }
    httpd_resp_sendstr_chunk(req, "</table></div></body></html>");
    return httpd_resp_sendstr_chunk(req, nullptr);
}

static esp_err_t compat_delete_get(httpd_req_t *req)
{
    std::string path = get_query_param(req, "name");
    bool recursive = query_bool(req, "recursive", false);
    esp_err_t err = app_fs::remove_path(path.c_str(), recursive);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    return redirect(req, "/file-manager");
}


static httpd_uri_t make_uri(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *))
{
    httpd_uri_t out = {};
    out.uri = uri;
    out.method = method;
    out.handler = handler;
    out.user_ctx = nullptr;
#if CONFIG_HTTPD_WS_SUPPORT
    out.is_websocket = false;
    out.handle_ws_control_frames = false;
    out.supported_subprotocol = nullptr;
#endif
    return out;
}

static esp_err_t static_get(httpd_req_t *req)
{
    std::string uri = req->uri;
    if (starts_with(uri, "/api/") || uri == "/builtin" || uri == "/file-manager") {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    }

    std::string fs_path = http_path_to_fs(req->uri);
    app_fs::FileStat st = {};
    if (app_fs::stat_path(fs_path.c_str(), st) == ESP_OK && st.exists && !st.is_dir) {
        return send_file(req, fs_path);
    }

    if (uri == "/") {
        return builtin_get(req);
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
}

esp_err_t start()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // This firmware intentionally exposes many modular API routes. Keep this
    // value above the number of registered handlers below, or consolidate API
    // groups into wildcard dispatchers if memory pressure becomes an issue.
    // Current route count is ~26 and expected to grow with service/audio APIs.
    config.max_uri_handlers = 255;
    config.uri_match_fn = httpd_uri_match_wildcard;
    ESP_LOGI(TAG, "HTTPD max URI handlers configured to %u; reduce or refactor to wildcard dispatchers if needed", static_cast<unsigned>(config.max_uri_handlers));

    ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &config), TAG, "httpd_start failed");

    httpd_uri_t builtin_uri = make_uri("/builtin", HTTP_GET, builtin_get);
    httpd_uri_t fm_uri = make_uri("/file-manager", HTTP_GET, file_manager_get);
    httpd_uri_t status_uri = make_uri("/api/status", HTTP_GET, api_status_get);
    httpd_uri_t terminal_uri = make_uri("/api/terminal/run", HTTP_POST, terminal_run_post);
#if CONFIG_HTTPD_WS_SUPPORT
    httpd_uri_t ws_terminal_uri = make_uri("/ws/terminal", HTTP_GET, terminal_ws_handler);
    ws_terminal_uri.is_websocket = true;
#endif
    httpd_uri_t fs_status_uri = make_uri("/api/fs/status", HTTP_GET, api_fs_status_get);
    httpd_uri_t fs_list_uri = make_uri("/api/fs/list", HTTP_GET, api_fs_list_get);
    httpd_uri_t files_list_uri = make_uri("/api/files/list", HTTP_GET, api_fs_list_get);
    httpd_uri_t fs_stat_uri = make_uri("/api/fs/stat", HTTP_GET, api_fs_stat_get);
    httpd_uri_t fs_read_uri = make_uri("/api/fs/read", HTTP_GET, api_fs_read_get);
    httpd_uri_t fs_download_uri = make_uri("/api/fs/download", HTTP_GET, api_fs_download_get);
    httpd_uri_t compat_download_uri = make_uri("/download", HTTP_GET, api_fs_download_get);
    httpd_uri_t fs_upload_uri = make_uri("/api/fs/upload", HTTP_POST, api_fs_upload_post);
    httpd_uri_t compat_upload_uri = make_uri("/upload", HTTP_POST, api_fs_upload_post);
    httpd_uri_t fs_mkdir_uri = make_uri("/api/fs/mkdir", HTTP_POST, api_fs_mkdir_post);
    httpd_uri_t fs_rename_uri = make_uri("/api/fs/rename", HTTP_POST, api_fs_rename_post);
    httpd_uri_t fs_copy_uri = make_uri("/api/fs/copy", HTTP_POST, api_fs_copy_post);
    httpd_uri_t fs_delete_uri = make_uri("/api/fs/delete", HTTP_POST, api_fs_delete_post);
    httpd_uri_t compat_delete_uri = make_uri("/delete", HTTP_GET, compat_delete_get);
    httpd_uri_t audio_status_uri = make_uri("/api/audio/status", HTTP_GET, api_audio_status_get);
    httpd_uri_t audio_config_default_uri = make_uri("/api/audio/config/default", HTTP_POST, api_audio_config_default_post);
    httpd_uri_t audio_ports_uri = make_uri("/api/audio/ports", HTTP_GET, api_audio_ports_get);
    httpd_uri_t audio_routes_uri = make_uri("/api/audio/routes", HTTP_GET, api_audio_routes_get);
    httpd_uri_t audio_config_get_uri = make_uri("/api/audio/config", HTTP_GET, api_audio_config_get);
    httpd_uri_t audio_config_set_uri = make_uri("/api/audio/config", HTTP_POST, api_audio_config_set_post);
    httpd_uri_t httpd_config_get_uri = make_uri("/api/httpd/config", HTTP_GET, api_httpd_config_get);
    httpd_uri_t httpd_config_post_uri = make_uri("/api/httpd/config", HTTP_POST, api_httpd_config_post);
    httpd_uri_t selftest_uri = make_uri("/api/selftest", HTTP_GET, api_selftest_get);
    httpd_uri_t static_uri = make_uri("/*", HTTP_GET, static_get);

    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &builtin_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fm_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &status_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &terminal_uri));
#if CONFIG_HTTPD_WS_SUPPORT
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &ws_terminal_uri));
#endif
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_status_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_list_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &files_list_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_stat_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_read_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_download_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &compat_download_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_upload_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &compat_upload_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_mkdir_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_rename_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_copy_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &fs_delete_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &compat_delete_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_status_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_config_default_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_ports_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_routes_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_config_get_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &audio_config_set_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &httpd_config_get_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &httpd_config_post_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &selftest_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &static_uri));

    ESP_LOGI(TAG, "HTTP server started");
    return ESP_OK;
}

} // namespace app_web
