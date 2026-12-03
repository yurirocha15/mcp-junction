#include "tls.hpp"

#include <exception>
#include <string>

namespace junction {

namespace {

/// The context of the gateway's connections as a TLS client with @p tls; throws ConfigError
/// naming @p key of @p source when a file cannot be used.
std::shared_ptr<const mcp::TlsClientContext> make_client_context(const UpstreamTls& tls,
                                                                 const std::string& source,
                                                                 const std::string& key) {
    mcp::TlsClientOptions options;
    options.use_system_roots = tls.system_roots;
    options.ca_files = tls.ca_files;
    options.client_certificate_file = tls.certificate_file;
    options.client_key_file = tls.key_file;
    try {
        return mcp::TlsClientContext::create(options);
    } catch (const std::exception& error) {
        throw ConfigError(source, key, error.what());
    }
}

}  // namespace

std::shared_ptr<const mcp::TlsServerContext> make_listen_tls(const Config& config) {
    if (!config.listen_tls) {
        return nullptr;
    }
    const auto& tls = *config.listen_tls;
    mcp::TlsServerOptions options;
    options.certificate_chain_file = tls.certificate_file;
    options.private_key_file = tls.key_file;
    if (!tls.client_ca_files.empty()) {
        options.client_auth = mcp::TlsServerOptions::ClientAuth::eRequired;
        options.client_ca_files = tls.client_ca_files;
    }
    options.min_version = tls.tls13_only ? mcp::TlsVersion::eTls13 : mcp::TlsVersion::eTls12;
    try {
        return mcp::TlsServerContext::create(options);
    } catch (const std::exception& error) {
        throw ConfigError(config.source, "listen.tls", error.what());
    }
}

std::shared_ptr<const mcp::TlsClientContext> make_upstream_tls(const Config& config,
                                                               const UpstreamConfig& upstream) {
    if (!upstream.tls) {
        return nullptr;
    }
    return make_client_context(*upstream.tls, config.source, "upstreams." + upstream.id + ".tls");
}

std::shared_ptr<const mcp::TlsClientContext> make_client_oauth_tls(const Config& config) {
    if (!config.client_oauth || !config.client_oauth->tls) {
        return nullptr;
    }
    return make_client_context(*config.client_oauth->tls, config.source, "auth.oauth.tls");
}

void check_tls(const Config& config) {
    (void)make_listen_tls(config);
    (void)make_client_oauth_tls(config);
    for (const auto& upstream : config.upstreams) {
        (void)make_upstream_tls(config, upstream);
    }
}

}  // namespace junction
