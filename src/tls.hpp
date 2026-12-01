#pragma once

#include "config.hpp"

#include <mcp/transport/tls.hpp>

#include <memory>

namespace junction {

/// The TLS context of the client endpoint. Throws ConfigError naming `listen.tls` when a file
/// cannot be read or the certificate and key do not match.
std::shared_ptr<const mcp::TlsServerContext> make_listen_tls(const Config& config);

/// The TLS context of an `https://` upstream with a `tls` entry, or null for the system's
/// defaults. Throws ConfigError naming the upstream's `tls` key when a file cannot be used.
std::shared_ptr<const mcp::TlsClientContext> make_upstream_tls(const Config& config,
                                                               const UpstreamConfig& upstream);

/// The TLS context the gateway fetches the OAuth issuer's metadata and keys with, or null for the
/// system's defaults. Throws ConfigError naming `auth.oauth.tls` when a file cannot be used.
std::shared_ptr<const mcp::TlsClientContext> make_client_oauth_tls(const Config& config);

/// Builds every TLS context of @p config once, so a file that cannot be used fails the check.
void check_tls(const Config& config);

}  // namespace junction
