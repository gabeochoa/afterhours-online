// The one opt-in translation unit for the standalone GNS backend.
//
// A game that wants GNS adds this file to its build and links
// GameNetworkingSockets_s (see scripts/build-gns.sh). Games that never
// compile this file have no GNS include or link dependency at all.
//
// This TU alone defines STANDALONELIB and the standalone bootstrap.

#define STEAMNETWORKINGSOCKETS_STANDALONELIB
// Without this, Windows declares dllimport __imp_ symbols. It has to
// precede every GNS header, the bootstrap's included.
#define STEAMNETWORKINGSOCKETS_STATIC_LINK
#include "gns_bootstrap_standalone.h"
#include "gns_impl.h"

namespace afterhours::online {

GnsTransport::GnsTransport(std::size_t max_peers)
    : impl_(std::make_unique<Impl>(max_peers)) {}
GnsTransport::~GnsTransport() { impl_->close(); }

bool GnsTransport::listen(std::uint16_t port) { return impl_->listen(port); }
bool GnsTransport::connect(std::string_view host, std::uint16_t port) {
  return impl_->connect(host, port);
}
void GnsTransport::close() { impl_->close(); }
bool GnsTransport::disconnect(PeerId peer) { return impl_->disconnect(peer); }
bool GnsTransport::send(PeerId to, std::span<const std::byte> payload,
                        Channel channel) {
  return impl_->send(to, payload, channel);
}
bool GnsTransport::broadcast(std::span<const std::byte> payload,
                             Channel channel) {
  return impl_->broadcast(payload, channel);
}
std::optional<Event> GnsTransport::poll() { return impl_->poll(); }

std::optional<ConnectionStats>
GnsTransport::connection_stats(PeerId peer) const {
  return impl_->connection_stats(peer);
}
PeerId GnsTransport::local_peer_id() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->local_id;
}
bool GnsTransport::is_server() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->server;
}
bool GnsTransport::is_open() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->open;
}
void GnsTransport::set_local_peer_id(PeerId peer) {
  std::lock_guard lock(detail::gns_mutex());
  if (!impl_->server) // a server's id is kServerPeer, not a suggestion
    impl_->local_id = peer;
}

std::vector<PeerId> GnsTransport::peers() const {
  std::lock_guard lock(detail::gns_mutex());
  std::vector<PeerId> out;
  if (impl_->server) {
    for (const auto &[peer, conn] : impl_->peer_to_conn) {
      out.push_back(peer);
      (void)conn;
    }
  } else if (impl_->client_connected) {
    out.push_back(kServerPeer);
  }
  return out;
}

std::size_t GnsTransport::max_peers() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->max_peers;
}

void GnsTransport::set_admission_policy(AdmissionPolicy policy) {
  std::lock_guard lock(detail::gns_mutex());
  impl_->admission_policy = std::move(policy);
}
std::size_t GnsTransport::parked_admissions() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->parked.size();
}
void GnsTransport::retry_parked_admissions() {
  impl_->retry_parked_admissions();
}
std::any GnsTransport::peer_user_data(PeerId peer) const {
  return impl_->peer_user_data(peer);
}
bool GnsTransport::set_peer_user_data(PeerId peer, std::any data) {
  return impl_->set_peer_user_data(peer, std::move(data));
}

void GnsTransport::set_address_family_policy(AddressFamilyPolicy policy) {
  std::lock_guard lock(detail::gns_mutex());
  impl_->address_policy = policy;
}

std::string GnsTransport::last_connect_error() const {
  std::lock_guard lock(detail::gns_mutex());
  return impl_->connect_error;
}

bool gns_backend_linked() { return true; }

} // namespace afterhours::online
