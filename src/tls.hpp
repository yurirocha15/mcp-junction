#pragma once

#include "config.hpp"

#include <mcp/transport/tls.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace junction {

/// What tells that a file changed without reading it: its device, inode, size and the time it
/// was last written; all zero for a file that cannot be read.
struct FileStamp {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::int64_t size = 0;
    std::int64_t written = 0;

    bool operator==(const FileStamp&) const = default;
};

/// The stamps of the certificate, key and client authority files of @p tls. Symbolic links are
/// followed, so a Kubernetes Secret volume swapping its data directory changes them.
std::vector<FileStamp> stamp_listen_tls(const ListenTls& tls);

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
