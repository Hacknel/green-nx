#pragma once

#include <atomic>
#include <string>
#include <vector>

namespace gnx {

// libcurl timings in milliseconds. A field stays -1 when curl did not
// report that measurement for this transfer.
struct HttpTiming {
    long dns_ms = -1;
    long connect_ms = -1;
    long tls_ms = -1;
    long ttfb_ms = -1;
    long total_ms = -1;
};

struct HttpResponse {
    long status = 0;
    std::string body;
    HttpTiming timing;
    int curl_code = 0;
    long os_errno = 0;
    long ssl_verify_result = -1;

    bool ok() const { return status >= 200 && status < 300; }
};

// dns, connect, tls, timeout, transfer, or ok. Uses curl timings only when
// the matching timer actually advanced.
const char* http_failure_stage(int curl_code, const HttpTiming& timing);

// Thin blocking wrapper over libcurl. One instance per thread.
class Http {
public:
    Http();
    ~Http();
    Http(const Http&) = delete;
    Http& operator=(const Http&) = delete;

    HttpResponse get(const std::string& url,
                     const std::vector<std::string>& headers = {});
    HttpResponse post(const std::string& url, const std::string& body,
                      const std::vector<std::string>& headers = {});
    HttpResponse del(const std::string& url,
                     const std::vector<std::string>& headers = {});

    static std::string urlencode(const std::string& value);

    // Release libcurl's process-wide state. Call once, after the last Http
    // object is gone and before the platform's socket service is torn down --
    // on the Switch, closing bsd:u with sockets still open unmaps the socket
    // transfer memory underneath them.
    static void global_cleanup();

    // Path to a CA bundle (cacert.pem) for TLS verification on platforms
    // without a system store (the Switch). Empty = use libcurl defaults.
    static void set_ca_bundle(std::string path);

    // Process-wide X-Forwarded-For, added to every request when non-empty.
    // Presents a supported-region IP to xCloud's geo gate (region bypass).
    // Empty clears it. Thread-safe; the app only changes it while no HTTP
    // worker is in flight (from Settings), and reads it under the same lock.
    static void set_forwarded_for(std::string ip);

    // When set, in-flight transfers abort promptly once *flag becomes true.
    // Lets a worker thread unblock its HTTP call at shutdown.
    void set_abort_flag(std::atomic<bool>* flag) { abort_flag_ = flag; }

    // Optional process-wide observer. Called after every transfer, including
    // failures. The callback must not throw.
    using Observer = void (*)(const char* method, const std::string& url,
                              const HttpResponse* response, long duration_ms,
                              const char* transport_error);
    static void set_observer(Observer observer);

private:
    HttpResponse request(const char* method, const std::string& url,
                         const std::string* body,
                         const std::vector<std::string>& headers);
    void* curl_ = nullptr;  // CURL*
    std::atomic<bool>* abort_flag_ = nullptr;
};

}  // namespace gnx
