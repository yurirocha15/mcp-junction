#include "tls.hpp"

#include <exception>

namespace junction {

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
    const auto& tls = *upstream.tls;
    mcp::TlsClientOptions options;
    options.use_system_roots = tls.system_roots;
    options.ca_files = tls.ca_files;
    options.client_certificate_file = tls.certificate_file;
    options.client_key_file = tls.key_file;
    try {
        return mcp::TlsClientContext::create(options);
    } catch (const std::exception& error) {
        throw ConfigError(config.source, "upstreams." + upstream.id + ".tls", error.what());
    }
}

std::shared_ptr<const mcp::TlsClientContext> make_client_oauth_tls(const Config& config) {
    if (!config.client_oauth || !config.client_oauth->tls) {
        return nullptr;
    }
    const auto& tls = *config.client_oauth->tls;
    mcp::TlsClientOptions options;
    options.use_system_roots = tls.system_roots;
    options.ca_files = tls.ca_files;
    options.client_certificate_file = tls.certificate_file;
    options.client_key_file = tls.key_file;
    try {
        return mcp::TlsClientContext::create(options);
    } catch (const std::exception& error) {
        throw ConfigError(config.source, "auth.oauth.tls", error.what());
    }
}

void check_tls(const Config& config) {
    (void)make_listen_tls(config);
    (void)make_client_oauth_tls(config);
    for (const auto& upstream : config.upstreams) {
        (void)make_upstream_tls(config, upstream);
    }
}

}  // namespace junction
