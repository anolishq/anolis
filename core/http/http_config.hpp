#pragma once

/**
 * @file http_config.hpp
 * @brief Settings for the HTTP server, as `runtime/config.hpp` parses them.
 */

#include <string>
#include <vector>

namespace anolis {
namespace runtime {

/**
 * @brief HTTP adapter settings for the runtime's REST surface.
 */
struct HttpConfig {
    bool enabled = true;                            // HTTP server enabled
    std::string bind = "127.0.0.1";                 // Bind address
    int port = 8080;                                // HTTP port
    std::vector<std::string> cors_allowed_origins;  // Browser origins allowed; empty = none, "*" = any (#540)
    bool cors_allow_credentials = false;            // Whether to emit Access-Control-Allow-Credentials
    int thread_pool_size = 40;                      // Worker thread pool size

    // Authentication (Bearer token). Non-loopback exposure requires auth (see the
    // startup guard in validate_config). With auth on, loopback requests need the
    // token too unless auth_exempt_loopback is set (validate_config warns).
    bool auth_enabled = false;          // Require a Bearer token on incoming requests
    std::string auth_token;             // Shared secret; falls back to ANOLIS_API_TOKEN env
    bool auth_exempt_loopback = false;  // Skip auth for requests from 127.0.0.1 / ::1
    bool allow_insecure_bind = false;   // Override the non-loopback-without-auth startup guard

    // TLS (HTTPS). Set both paths to serve over TLS (httplib::SSLServer); leave
    // empty for plain HTTP. Strongly recommended whenever auth is used on a
    // non-loopback bind (a Bearer token over plaintext is sniffable).
    std::string tls_cert_path;  // PEM certificate (chain) path
    std::string tls_key_path;   // PEM private key path
};

}  // namespace runtime
}  // namespace anolis
