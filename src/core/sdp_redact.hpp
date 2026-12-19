#pragma once

#include <string>

namespace gnx {

// Replace ice-pwd values in an SDP blob so stream logs keep ICE diagnostics
// without writing the session password.
inline std::string redact_sdp_secrets(const std::string& sdp) {
    std::string out = sdp;
    const std::string key = "a=ice-pwd:";
    size_t at = 0;
    while ((at = out.find(key, at)) != std::string::npos) {
        size_t value = at + key.size();
        size_t end = out.find_first_of("\r\n", value);
        if (end == std::string::npos) end = out.size();
        out.replace(value, end - value, "[redacted]");
        at = value + 10;
    }
    return out;
}

}  // namespace gnx
