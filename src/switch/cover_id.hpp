#pragma once

#include <cctype>
#include <string>

namespace gnx {

// Title ids are Xbox catalog tokens. Anything else is rejected before it is
// used as a file name.
inline bool cover_title_id_ok(const std::string& title_id) {
    if (title_id.empty() || title_id.size() > 64) return false;
    for (unsigned char c : title_id) {
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

}  // namespace gnx
