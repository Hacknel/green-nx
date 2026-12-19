#pragma once

#include <string>

#include "http.hpp"

namespace gnx {

// One plain-text report per process. Writes are best-effort: a full or
// read-only card sets write_failed and never throws into the caller.
constexpr unsigned kDebugReportLimit = 256 * 1024;

void debug_report_begin(const std::string& path,
                        const std::string& previous_path);
void debug_report_close();
void debug_report_event(const char* category, const std::string& message,
                        bool flush = true);
void debug_report_sample(const std::string& message);
bool debug_report_write_failed();
bool debug_report_active();
std::string debug_report_path();

// Strip credentials, tokens, cookies, SDP secrets, IP addresses and MACs.
std::string sanitize_diagnostic(const std::string& text);

// Host plus path, with query strings and session ids removed.
std::string diagnostic_endpoint(const std::string& url);

// Selected, sanitized fields from a service JSON body. Never the raw body.
std::string summarize_service_body(const std::string& body);

// ICE candidate type only ("host", "srflx", "relay", "prflx", or "other").
std::string ice_candidate_kind(const std::string& candidate);

void debug_report_http(const char* method, const std::string& url,
                       const HttpResponse* response, long duration_ms,
                       const char* transport_error);

}  // namespace gnx
