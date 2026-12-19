#include "debug_report.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../../vendor/json.hpp"

using nlohmann::json;

namespace gnx {
namespace {

std::mutex g_mutex;
FILE* g_file = nullptr;
std::string g_path;
unsigned g_written = 0;
bool g_failed = false;
bool g_truncated = false;
std::chrono::steady_clock::time_point g_started{};

long elapsed_ms() {
    if (g_started.time_since_epoch().count() == 0) return 0;
    return static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - g_started)
            .count());
}

bool interesting_success(const std::string& url) {
    static const char* keys[] = {
        "login.microsoftonline.com", "login.live.com", "user.auth.xboxlive.com",
        "xsts.auth.xboxlive.com",    "gssv-play-prod.xboxlive.com",
        "/v5/sessions/",             "/v2/login/"};
    for (const char* key : keys)
        if (url.find(key) != std::string::npos) return true;
    return false;
}

void write_locked(const std::string& line, bool flush, bool critical) {
    if (!g_file) return;
    if (g_truncated && !critical) return;
    const unsigned reserve = 512;
    if (g_written + line.size() + 1 > kDebugReportLimit - reserve) {
        if (!g_truncated) {
            const char* note = "[report] truncated at 256 KiB\n";
            if (std::fputs(note, g_file) >= 0)
                g_written += static_cast<unsigned>(std::strlen(note));
            g_truncated = true;
            std::fflush(g_file);
        }
        if (!critical || g_written + line.size() + 1 > kDebugReportLimit)
            return;
    }
    if (std::fputs(line.c_str(), g_file) < 0 || std::fputc('\n', g_file) < 0) {
        g_failed = true;
        return;
    }
    g_written += static_cast<unsigned>(line.size() + 1);
    if (flush && std::fflush(g_file) != 0) g_failed = true;
}

std::string lower_copy(std::string value) {
    for (char& c : value)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return value;
}

bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

void redact_after(std::string& text, const std::string& key) {
    std::string lower = lower_copy(text);
    std::string needle = lower_copy(key);
    size_t at = 0;
    while ((at = lower.find(needle, at)) != std::string::npos) {
        size_t value = at + needle.size();
        while (value < text.size() &&
               (text[value] == ' ' || text[value] == '"' || text[value] == '\'' ||
                text[value] == '=' || text[value] == ':'))
            ++value;
        size_t end = value;
        while (end < text.size() && text[end] != '"' && text[end] != '\'' &&
               text[end] != ' ' && text[end] != '&' && text[end] != '\r' &&
               text[end] != '\n' && text[end] != ',' && text[end] != '}')
            ++end;
        if (end > value) {
            text.replace(value, end - value, "[redacted]");
            lower = lower_copy(text);
        }
        at = value + 10;
    }
}

void redact_ipv4(std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] >= '0' && text[i] <= '9' &&
            (i == 0 || (!(text[i - 1] >= '0' && text[i - 1] <= '9') &&
                        text[i - 1] != '.'))) {
            int parts = 0;
            size_t j = i;
            bool ok = true;
            while (parts < 4 && ok) {
                size_t start = j;
                int value = 0;
                int digits = 0;
                while (j < text.size() && text[j] >= '0' && text[j] <= '9' &&
                       digits < 3) {
                    value = value * 10 + (text[j] - '0');
                    ++j;
                    ++digits;
                }
                if (digits == 0 || value > 255) ok = false;
                ++parts;
                if (parts < 4) {
                    if (j < text.size() && text[j] == '.')
                        ++j;
                    else
                        ok = false;
                }
                (void)start;
            }
            bool boundary = j >= text.size() ||
                            !((text[j] >= '0' && text[j] <= '9') || text[j] == '.');
            if (ok && parts == 4 && boundary) {
                out += "[ip]";
                i = j;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    text.swap(out);
}

void redact_mac(std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (i + 17 <= text.size()) {
            bool mac = true;
            for (int n = 0; n < 6 && mac; ++n) {
                size_t at = i + static_cast<size_t>(n) * 3;
                if (!is_hex(text[at]) || !is_hex(text[at + 1])) mac = false;
                if (n < 5 && text[at + 2] != ':' && text[at + 2] != '-')
                    mac = false;
            }
            if (mac) {
                out += "[mac]";
                i += 17;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    text.swap(out);
}

void redact_uuid(std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (i + 36 <= text.size()) {
            bool uuid = true;
            for (int n = 0; n < 36 && uuid; ++n) {
                char c = text[i + static_cast<size_t>(n)];
                if (n == 8 || n == 13 || n == 18 || n == 23)
                    uuid = c == '-';
                else
                    uuid = is_hex(c);
            }
            bool before = i == 0 || !is_hex(text[i - 1]);
            bool after = i + 36 >= text.size() || !is_hex(text[i + 36]);
            if (uuid && before && after) {
                out += "{uuid}";
                i += 36;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    text.swap(out);
}

void redact_ipv6(std::string& text) {
    // Full or compressed IPv6, including Teredo. Leave clock times alone by
    // requiring at least two colons.
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (is_hex(text[i]) || text[i] == ':') {
            size_t j = i;
            int colons = 0;
            int hexes = 0;
            while (j < text.size() && (is_hex(text[j]) || text[j] == ':')) {
                if (text[j] == ':')
                    ++colons;
                else
                    ++hexes;
                ++j;
            }
            bool boundary_before =
                i == 0 || !(is_hex(text[i - 1]) || text[i - 1] == ':');
            bool boundary_after =
                j >= text.size() || !(is_hex(text[j]) || text[j] == ':');
            if (boundary_before && boundary_after && colons >= 2 && hexes >= 2) {
                out += "[ip]";
                i = j;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    text.swap(out);
}

std::string json_scalar(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number() || value.is_boolean()) return value.dump();
    return "";
}

void append_field(std::string& out, const char* name, const json& node,
                  const char* key) {
    if (!node.is_object() || !node.contains(key)) return;
    std::string value = json_scalar(node[key]);
    if (value.empty()) return;
    if (value.size() > 160) value.resize(160);
    if (!out.empty()) out += " ";
    out += name;
    out += "=";
    out += sanitize_diagnostic(value);
}

}  // namespace

std::string sanitize_diagnostic(const std::string& text) {
    std::string out = text;
    redact_after(out, "authorization: bearer");
    redact_after(out, "authorization: xbl3.0");
    redact_after(out, "bearer ");
    redact_after(out, "access_token");
    redact_after(out, "refresh_token");
    redact_after(out, "device_code");
    redact_after(out, "user_code");
    redact_after(out, "gstoken");
    redact_after(out, "gs_token");
    redact_after(out, "cookie:");
    redact_after(out, "a=ice-pwd:");
    redact_after(out, "ice-pwd");
    redact_after(out, "password");
    redact_after(out, "accesskey");
    redact_after(out, "clientappinstallid");
    redact_after(out, "a=ice-ufrag:");
    redact_uuid(out);
    redact_mac(out);
    redact_ipv4(out);
    redact_ipv6(out);
    return out;
}

std::string diagnostic_endpoint(const std::string& url) {
    std::string clean = url;
    size_t scheme = clean.find("://");
    size_t host_at = scheme == std::string::npos ? 0 : scheme + 3;
    size_t slash = clean.find('/', host_at);
    std::string host =
        slash == std::string::npos ? clean.substr(host_at) : clean.substr(host_at, slash - host_at);
    size_t at = host.find('@');
    if (at != std::string::npos) host = host.substr(at + 1);
    std::string path = slash == std::string::npos ? "/" : clean.substr(slash);
    size_t query = path.find('?');
    if (query != std::string::npos) path.resize(query);
    size_t hash = path.find('#');
    if (hash != std::string::npos) path.resize(hash);

    const std::string marker = "/v5/sessions/";
    size_t sessions = path.find(marker);
    if (sessions != std::string::npos) {
        size_t platform = sessions + marker.size();
        size_t platform_end = path.find('/', platform);
        if (platform_end != std::string::npos) {
            size_t id_end = path.find('/', platform_end + 1);
            std::string verb = id_end == std::string::npos
                                   ? std::string()
                                   : path.substr(id_end);
            // /play and /active are not session ids.
            std::string maybe = path.substr(
                platform_end + 1,
                (id_end == std::string::npos ? path.size() : id_end) -
                    (platform_end + 1));
            if (maybe != "play" && maybe != "active")
                path = path.substr(0, platform_end + 1) + "{session}" + verb;
        }
    }
    return sanitize_diagnostic(host + " " + path);
}

std::string summarize_service_body(const std::string& body) {
    if (body.empty()) return "empty body";
    json parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return "non-json body bytes=" + std::to_string(body.size());
    std::string out;
    append_field(out, "state", parsed, "state");
    append_field(out, "error", parsed, "error");
    append_field(out, "code", parsed, "code");
    append_field(out, "message", parsed, "message");
    if (parsed.contains("sessionPath") && parsed["sessionPath"].is_string()) {
        if (!out.empty()) out += " ";
        out += "sessionPath=present";
    }
    if (parsed.contains("errorDetails") && parsed["errorDetails"].is_object()) {
        const json& details = parsed["errorDetails"];
        append_field(out, "errorCode", details, "code");
        append_field(out, "errorMessage", details, "message");
        append_field(out, "errorDetailsCode", details, "errorCode");
    }
    if (out.empty()) return "json fields omitted";
    return out;
}

std::string ice_candidate_kind(const std::string& candidate) {
    size_t at = candidate.find(" typ ");
    if (at == std::string::npos) return "other";
    at += 5;
    size_t end = candidate.find(' ', at);
    std::string kind = candidate.substr(
        at, end == std::string::npos ? std::string::npos : end - at);
    if (kind == "host" || kind == "srflx" || kind == "relay" || kind == "prflx")
        return kind;
    return "other";
}

void debug_report_begin(const std::string& path,
                        const std::string& previous_path) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        std::fclose(g_file);
        g_file = nullptr;
    }
    g_path = path;
    g_written = 0;
    g_failed = false;
    g_truncated = false;
    g_started = std::chrono::steady_clock::now();
    if (!previous_path.empty()) {
        std::remove(previous_path.c_str());
        std::rename(path.c_str(), previous_path.c_str());
    }
    g_file = std::fopen(path.c_str(), "w");
    if (!g_file) {
        g_failed = true;
        return;
    }
    std::setvbuf(g_file, nullptr, _IOLBF, 0);
}

void debug_report_close() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_file) return;
    write_locked("[+" + std::to_string(elapsed_ms()) + "ms] app| report closed",
                 true, true);
    std::fclose(g_file);
    g_file = nullptr;
}

void debug_report_event(const char* category, const std::string& message,
                        bool flush) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string line = "[+" + std::to_string(elapsed_ms()) + "ms] " +
                       (category ? category : "event") + "| " +
                       sanitize_diagnostic(message);
    write_locked(line, flush, true);
}

void debug_report_sample(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string line = "[+" + std::to_string(elapsed_ms()) + "ms] metric| " +
                       sanitize_diagnostic(message);
    write_locked(line, true, false);
}

bool debug_report_write_failed() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_failed;
}

bool debug_report_active() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_file != nullptr;
}

std::string debug_report_path() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_path;
}

void debug_report_http(const char* method, const std::string& url,
                       const HttpResponse* response, long duration_ms,
                       const char* transport_error) {
    const bool failed =
        transport_error || !response || !response->ok();
    if (!failed && !interesting_success(url)) return;

    std::string line = std::string(method ? method : "?") + " " +
                       diagnostic_endpoint(url) + " duration_ms=" +
                       std::to_string(duration_ms);
    if (response) {
        line += " curl=" + std::to_string(response->curl_code);
        line += " stage=";
        line += http_failure_stage(response->curl_code, response->timing);
        if (response->os_errno)
            line += " errno=" + std::to_string(response->os_errno);
        if (response->ssl_verify_result >= 0)
            line += " ssl_verify=" + std::to_string(response->ssl_verify_result);
    }
    if (transport_error) {
        line += " transport=";
        line += transport_error;
    } else if (response) {
        line += " http=" + std::to_string(response->status);
        const HttpTiming& t = response->timing;
        if (t.dns_ms >= 0) line += " dns_ms=" + std::to_string(t.dns_ms);
        if (t.connect_ms >= 0)
            line += " connect_ms=" + std::to_string(t.connect_ms);
        if (t.tls_ms >= 0) line += " tls_ms=" + std::to_string(t.tls_ms);
        if (t.ttfb_ms >= 0) line += " ttfb_ms=" + std::to_string(t.ttfb_ms);
        if (t.total_ms >= 0) line += " total_ms=" + std::to_string(t.total_ms);
        if (!response->ok())
            line += " body " + summarize_service_body(response->body);
    }
    debug_report_event("http", line, true);
}

}  // namespace gnx
