#pragma once

#include <optional>
#include <string>
#include <vector>

#include "http.hpp"

namespace gnx {

struct DeviceCode {
    std::string user_code;
    std::string verification_uri;
    // verification_uri with the code already in it, for the sign-in QR: a
    // phone that scans it lands on the code screen with nothing to type.
    std::string verification_uri_complete;
    std::string message;
    std::string device_code;
    int interval_secs = 5;
    int expires_in_secs = 900;
};

enum class PollResult { Pending, Authorized, Expired };

// RFC 8628: slow_down increases the polling interval by 5 seconds and that
// longer interval stays in force for later polls. authorization_pending leaves
// the interval unchanged. Returns the interval to use after this poll error.
int device_code_poll_interval(const std::string& error, int interval_secs);

struct ServerRegion {
    std::string name;      // label from the login response, or the host
    std::string base_uri;  // https://<region>.gssv-play-prod.xboxlive.com
    bool is_default = false;
};

struct EndpointCredentials {
    std::string host;   // e.g. https://uks.gssv-play-prod.xboxlive.com
    std::string token;  // gsToken bearer
    std::vector<ServerRegion> regions;
};

struct StreamingCredentials {
    EndpointCredentials home;
    // Why the xhome (remote play) login failed, if it did. An account with no
    // console attached is a normal case, so this is not an error by itself --
    // but starting a home stream without it never works, and the caller should
    // say so rather than build a request against an empty host.
    std::string home_error;
    EndpointCredentials cloud;
    // Why the xgpuweb (cloud) login failed, if it did. Xbox answers 404 "Not
    // Implemented /v2/login/user" to accounts or IPs its geo gate does not
    // serve (Region bypass is the workaround). That must not take a linked
    // console's remote play down with it, so the caller decides what it can
    // still do; an empty host means cloud is unavailable.
    std::string cloud_error;
    std::optional<EndpointCredentials> cloud_f2p;
    // Why the ad-supported login failed, if it did. Missing this offering is
    // normal for many accounts, so it is not a login failure by itself.
    std::string cloud_f2p_error;
};

// Use preferred_uri when that offering listed it. An empty preference, or a
// URI the login response did not offer, leaves the default host unchanged.
// Returns true when the preferred host was applied.
bool apply_preferred_region(EndpointCredentials& credentials,
                            const std::string& preferred_uri);

struct XboxProfile {
    std::string gamertag;
    std::string gamerscore;
    std::string avatar_url;
};

// Microsoft device-code OAuth + Xbox Live token chain + xCloud (GSSV) login.
// Mirrors the flow used by xbox.com/play and open clients (Greenlight, green-vita).
class XboxAuth {
public:
    explicit XboxAuth(std::string token_store_path);

    bool has_saved_login() const { return !refresh_token_.empty(); }
    void logout();

    // Point at a different token store and reload from it -- used to switch
    // between accounts without recreating the object (the streaming engine
    // holds a reference to it).
    void set_token_store(std::string path);

    DeviceCode request_device_code();
    PollResult poll_device_code(DeviceCode& code);

    // When set, in-flight auth HTTP calls abort promptly once *flag becomes
    // true. Lets the sign-in worker unblock at shutdown (same contract as
    // Http::set_abort_flag).
    void set_abort_flag(std::atomic<bool>* flag) { http_.set_abort_flag(flag); }

    // Full chain: refresh -> XSTS user token -> XSTS gssv authorize ->
    // per-offering streaming logins (xhome, xgpuweb, xgpuwebf2p).
    StreamingCredentials fetch_streaming_credentials();

    XboxProfile fetch_profile();

    // Short-lived MSA token used by the session /connect handshake.
    std::string fetch_passport_token();

private:
    std::string refresh_user_token();  // returns MSA access token
    std::string xsts_user_authenticate(const std::string& access_token);
    // returns {token, uhs}
    std::pair<std::string, std::string> xsts_authorize(
        const std::string& user_token, const std::string& relying_party);
    EndpointCredentials streaming_login(const std::string& gssv_token,
                                        const std::string& offering);

    void save_refresh_token(const std::string& token);
    void load_refresh_token();

    Http http_;
    std::string store_path_;
    std::string refresh_token_;
};

}  // namespace gnx
