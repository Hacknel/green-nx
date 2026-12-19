#include "auth.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>

#include "debug_report.hpp"

#include "../../vendor/json.hpp"

using nlohmann::json;

namespace gnx {

namespace {

// Public client id used by open xCloud clients for the device-code flow.
constexpr const char* kClientId = "1f907974-e22b-4810-a9de-d9647380c97e";
constexpr const char* kScope = "xboxlive.signin openid profile offline_access";
constexpr const char* kDeviceCodeUrl =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/devicecode";
constexpr const char* kTokenUrl =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/token";

json parse_json(const HttpResponse& response, const char* label) {
    json parsed = json::parse(response.body, nullptr, false);
    if (parsed.is_discarded()) {
        debug_report_event("auth", std::string(label) + ": invalid JSON");
        throw std::runtime_error(std::string(label) + ": invalid JSON");
    }
    return parsed;
}

json expect_ok(const HttpResponse& response, const char* label) {
    if (!response.ok()) {
        std::string summary = summarize_service_body(response.body);
        debug_report_event("auth", std::string(label) + " rejected http=" +
                                       std::to_string(response.status) + " " +
                                       summary);
        throw std::runtime_error(std::string(label) + " failed with HTTP " +
                                 std::to_string(response.status) + ": " +
                                 summary);
    }
    return parse_json(response, label);
}

const std::vector<std::string> kFormHeaders = {
    "Content-Type: application/x-www-form-urlencoded"};
const std::vector<std::string> kXblHeaders = {
    "Content-Type: application/json", "x-xbl-contract-version: 1"};

}  // namespace

XboxAuth::XboxAuth(std::string token_store_path)
    : store_path_(std::move(token_store_path)) {
    load_refresh_token();
}

void XboxAuth::logout() {
    refresh_token_.clear();
    std::remove(store_path_.c_str());
}

void XboxAuth::set_token_store(std::string path) {
    store_path_ = std::move(path);
    refresh_token_.clear();
    load_refresh_token();
}

void XboxAuth::save_refresh_token(const std::string& token) {
    refresh_token_ = token;
    std::ofstream out(store_path_, std::ios::trunc);
    out << json{{"refresh_token", token}}.dump(2);
}

void XboxAuth::load_refresh_token() {
    std::ifstream in(store_path_);
    if (!in) return;
    json data = json::parse(in, nullptr, false);
    if (!data.is_discarded())
        refresh_token_ = data.value("refresh_token", "");
}

DeviceCode XboxAuth::request_device_code() {
    debug_report_event("auth", "device-code request start");
    std::string body = std::string("client_id=") + kClientId +
                       "&scope=" + Http::urlencode(kScope);
    json response =
        expect_ok(http_.post(kDeviceCodeUrl, body, kFormHeaders), "device code");
    debug_report_event("auth", "device-code request finished");

    DeviceCode code;
    code.user_code = response.at("user_code");
    code.device_code = response.at("device_code");
    code.verification_uri = response.at("verification_uri");
    // Entra returns verification_uri_complete only for tenants that opt in;
    // the consumers endpoint does not, so build it the documented way. The
    // separator the UI adds to the code is not part of it.
    code.verification_uri_complete =
        response.value("verification_uri_complete", "");
    if (code.verification_uri_complete.empty()) {
        std::string bare;
        for (char c : code.user_code)
            if (c != '-' && c != ' ') bare += c;
        code.verification_uri_complete =
            code.verification_uri + "?otc=" + Http::urlencode(bare);
    }
    code.message = response.value("message", "");
    code.interval_secs = response.value("interval", 5);
    code.expires_in_secs = response.value("expires_in", 900);
    return code;
}

int device_code_poll_interval(const std::string& error, int interval_secs) {
    if (interval_secs < 1) interval_secs = 1;
    if (error == "slow_down") return interval_secs + 5;
    return interval_secs;
}

PollResult XboxAuth::poll_device_code(DeviceCode& code) {
    std::string body =
        std::string(
            "grant_type=urn:ietf:params:oauth:grant-type:device_code") +
        "&client_id=" + kClientId + "&device_code=" + code.device_code;
    HttpResponse response = http_.post(kTokenUrl, body, kFormHeaders);

    if (!response.ok()) {
        json error = parse_json(response, "device code poll");
        std::string kind = error.value("error", "");
        if (kind == "authorization_pending" || kind == "slow_down") {
            code.interval_secs =
                device_code_poll_interval(kind, code.interval_secs);
            if (kind == "slow_down")
                debug_report_event("auth", "device-code poll slow_down interval_s=" +
                                               std::to_string(code.interval_secs));
            return PollResult::Pending;
        }
        if (kind == "expired_token" || kind == "bad_verification_code") {
            debug_report_event("auth", "device-code poll expired");
            return PollResult::Expired;
        }
        debug_report_event("auth", "device-code poll rejected error=" + kind);
        throw std::runtime_error("device code poll rejected: " + kind);
    }

    json token = parse_json(response, "device code poll");
    save_refresh_token(token.at("refresh_token"));
    debug_report_event("auth", "device-code poll authorized");
    return PollResult::Authorized;
}

std::string XboxAuth::refresh_user_token() {
    if (refresh_token_.empty())
        throw std::runtime_error("not signed in — run login first");

    debug_report_event("auth", "token refresh start");
    const auto started = std::chrono::steady_clock::now();
    std::string body = std::string("client_id=") + kClientId +
                       "&grant_type=refresh_token&refresh_token=" +
                       refresh_token_ + "&scope=" + Http::urlencode(kScope);
    HttpResponse response = http_.post(kTokenUrl, body, kFormHeaders);
    const long duration_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started)
            .count());
    if (!response.ok()) {
        json error = parse_json(response, "token refresh");
        debug_report_event("auth", "token refresh failed http=" +
                                       std::to_string(response.status) +
                                       " duration_ms=" +
                                       std::to_string(duration_ms) + " " +
                                       summarize_service_body(response.body));
        if (error.value("error", "") == "invalid_grant") {
            logout();
            throw std::runtime_error(
                "saved login expired; please sign in again");
        }
        throw std::runtime_error("token refresh failed with HTTP " +
                                 std::to_string(response.status));
    }
    debug_report_event("auth", "token refresh finished duration_ms=" +
                                   std::to_string(duration_ms));

    json token = parse_json(response, "token refresh");
    save_refresh_token(token.at("refresh_token"));
    return token.at("access_token");
}

std::string XboxAuth::xsts_user_authenticate(const std::string& access_token) {
    json body = {
        {"Properties",
         {{"AuthMethod", "RPS"},
          {"RpsTicket", "d=" + access_token},
          {"SiteName", "user.auth.xboxlive.com"}}},
        {"RelyingParty", "http://auth.xboxlive.com"},
        {"TokenType", "JWT"},
    };
    json response = expect_ok(
        http_.post("https://user.auth.xboxlive.com/user/authenticate",
                   body.dump(), kXblHeaders),
        "XSTS user authenticate");
    return response.at("Token");
}

std::pair<std::string, std::string> XboxAuth::xsts_authorize(
    const std::string& user_token, const std::string& relying_party) {
    json body = {
        {"Properties",
         {{"SandboxId", "RETAIL"}, {"UserTokens", {user_token}}}},
        {"RelyingParty", relying_party},
        {"TokenType", "JWT"},
    };
    json response = expect_ok(
        http_.post("https://xsts.auth.xboxlive.com/xsts/authorize",
                   body.dump(), kXblHeaders),
        "XSTS authorize");

    std::string uhs;
    if (response.contains("DisplayClaims")) {
        const json& xui = response["DisplayClaims"].value("xui", json::array());
        if (!xui.empty()) uhs = xui.front().value("uhs", "");
    }
    return {response.at("Token"), uhs};
}

EndpointCredentials XboxAuth::streaming_login(const std::string& gssv_token,
                                              const std::string& offering) {
    json body = {{"token", gssv_token}, {"offeringId", offering}};
    json response = expect_ok(
        http_.post("https://" + offering +
                       ".gssv-play-prod.xboxlive.com/v2/login/user",
                   body.dump(),
                   {"Content-Type: application/json",
                    "x-gssv-client: XboxComBrowser"}),
        ("streaming login " + offering).c_str());

    EndpointCredentials credentials;
    credentials.token = response.at("gsToken");
    for (const json& region :
         response.at("offeringSettings").value("regions", json::array())) {
        ServerRegion entry;
        entry.base_uri = region.value("baseUri", "");
        if (entry.base_uri.empty()) continue;
        entry.name = region.value("name", "");
        if (entry.name.empty()) {
            std::string host = entry.base_uri;
            size_t scheme = host.find("://");
            if (scheme != std::string::npos) host = host.substr(scheme + 3);
            size_t dot = host.find('.');
            entry.name = dot == std::string::npos ? host : host.substr(0, dot);
        }
        entry.is_default = region.value("isDefault", false);
        if (entry.is_default) credentials.host = entry.base_uri;
        credentials.regions.push_back(std::move(entry));
    }
    if (credentials.host.empty())
        throw std::runtime_error("streaming login " + offering +
                                 ": no default region");
    return credentials;
}

bool apply_preferred_region(EndpointCredentials& credentials,
                            const std::string& preferred_uri) {
    if (preferred_uri.empty()) return false;
    for (const ServerRegion& region : credentials.regions) {
        if (region.base_uri == preferred_uri) {
            credentials.host = preferred_uri;
            return true;
        }
    }
    return false;
}

StreamingCredentials XboxAuth::fetch_streaming_credentials() {
    debug_report_event("auth", "streaming credential chain start");
    const auto started = std::chrono::steady_clock::now();
    std::string access_token = refresh_user_token();
    std::string user_token = xsts_user_authenticate(access_token);
    auto [gssv_token, uhs] =
        xsts_authorize(user_token, "http://gssv.xboxlive.com/");
    (void)uhs;

    StreamingCredentials credentials;
    try {
        credentials.home = streaming_login(gssv_token, "xhome");
    } catch (const std::exception& error) {
        // No console attached to the account — cloud-only is fine. Keep the
        // reason: it is the only explanation available if the user then tries
        // to stream from a console anyway.
        credentials.home_error = error.what();
    }
    try {
        credentials.cloud = streaming_login(gssv_token, "xgpuweb");
    } catch (const std::exception& error) {
        // Same reasoning as the xhome login above: a console can still be
        // streamed without the cloud offering. Only when neither is left is
        // there nothing to show, and then the cloud reason is the one to name.
        credentials.cloud_error = error.what();
        if (credentials.home.host.empty()) throw;
    }
    try {
        credentials.cloud_f2p = streaming_login(gssv_token, "xgpuwebf2p");
    } catch (const std::exception& error) {
        credentials.cloud_f2p = std::nullopt;
        credentials.cloud_f2p_error = error.what();
        if (credentials.cloud_f2p_error.find("OfferingAccessDenied") !=
            std::string::npos)
            debug_report_event(
                "auth",
                "xgpuwebf2p OfferingAccessDenied; cloud login remains " +
                    std::string(credentials.cloud.host.empty() ? "unavailable"
                                                               : "ready"));
    }
    const long duration_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started)
            .count());
    debug_report_event(
        "auth",
        std::string("streaming credential chain finished duration_ms=") +
            std::to_string(duration_ms) +
            " cloud=" + (credentials.cloud.host.empty() ? "unavailable" : "ready") +
            " home=" + (credentials.home.host.empty() ? "unavailable" : "ready") +
            " f2p=" + (credentials.cloud_f2p ? "ready" : "unavailable") +
            " regions=" + std::to_string(credentials.cloud.regions.size()));
    return credentials;
}

std::string XboxAuth::fetch_passport_token() {
    refresh_user_token();
    if (refresh_token_.empty())
        throw std::runtime_error("not signed in");
    std::string body =
        std::string("client_id=") + kClientId +
        "&scope=service::http://Passport.NET/purpose::"
        "PURPOSE_XBOX_CLOUD_CONSOLE_TRANSFER_TOKEN"
        "&grant_type=refresh_token&refresh_token=" + refresh_token_;
    json response =
        expect_ok(http_.post("https://login.live.com/oauth20_token.srf", body,
                             kFormHeaders),
                  "passport token");
    return response.at("access_token");
}

XboxProfile XboxAuth::fetch_profile() {
    std::string access_token = refresh_user_token();
    std::string user_token = xsts_user_authenticate(access_token);
    auto [xbl_token, uhs] = xsts_authorize(user_token, "http://xboxlive.com");

    json response = expect_ok(
        http_.get("https://profile.xboxlive.com/users/me/profile/settings"
                  "?settings=GameDisplayPicRaw,Gamertag,Gamerscore",
                  {"x-xbl-contract-version: 3",
                   "Authorization: XBL3.0 x=" + uhs + ";" + xbl_token}),
        "profile");

    XboxProfile profile;
    for (const json& user :
         response.value("profileUsers", json::array())) {
        for (const json& setting : user.value("settings", json::array())) {
            std::string id = setting.value("id", "");
            std::string value = setting.value("value", "");
            if (id == "Gamertag") profile.gamertag = value;
            else if (id == "Gamerscore") profile.gamerscore = value;
            else if (id == "GameDisplayPicRaw") profile.avatar_url = value;
        }
    }
    return profile;
}

}  // namespace gnx
