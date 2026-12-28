#pragma once

// In-process transport. It gives games and tests the same server/client
// topology as a socket backend without sockets, threads, ports, or timing.

#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "core.h"

namespace afterhours::online {

struct LocalHub {
  struct Inbox {
    std::mutex mutex;
    std::deque<Event> events;
    bool removed = false; // dropped by a peer: a later close() must not re-announce it
  };

  struct Parked {
    std::shared_ptr<Inbox> inbox;
    std::any user_data;
  };

  mutable std::mutex mutex;
  std::map<PeerId, std::shared_ptr<Inbox>> inboxes;
  std::map<PeerId, Parked> parked;
  AdmissionPolicy admission_policy;
  std::size_t max_peers = 0;
  std::map<PeerId, std::any> user_data;
  std::uint16_t listen_port = 0;
  PeerId next_peer_id = kFirstRemotePeer;
  bool has_server = false;
  // Which server this is. A policy runs unlocked, and the server that
  // asked it may be gone -- or replaced -- by the time it answers.
  std::uint64_t generation = 0;
};

class LocalTransport final : public Transport {
public:
  // 0, the default, is uncapped -- unlike GNS, where 0 cannot listen.
  explicit LocalTransport(std::shared_ptr<LocalHub> hub,
                          std::size_t max_peers = 0)
      : hub_(std::move(hub)), max_peers_(max_peers) {}

  [[nodiscard]] std::size_t max_peers() const { return max_peers_; }

  ~LocalTransport() override { close(); }

  bool listen(std::uint16_t port) override {
    if (!hub_ || open_)
      return false;
    std::lock_guard lock(hub_->mutex);
    if (hub_->has_server)
      return false;
    inbox = std::make_shared<LocalHub::Inbox>();
    hub_->inboxes[kServerPeer] = inbox;
    hub_->admission_policy = admission_policy;
    hub_->max_peers = max_peers_;
    hub_->listen_port = port;
    hub_->has_server = true;
    ++hub_->generation;
    local_id_ = kServerPeer;
    server_ = true;
    open_ = true;
    return true;
  }

  bool connect(std::string_view, std::uint16_t) override {
    if (!hub_ || open_)
      return false;
    const auto snapshot = admission_snapshot();
    if (!snapshot ||
        (snapshot->request.max_peers &&
         snapshot->request.connected_peers >= snapshot->request.max_peers))
      return false; // capacity first: policy is not asked without room
    const AdmissionDecision decision =
        detail::evaluate_admission(snapshot->policy, snapshot->request);
    if (decision.kind == AdmissionDecision::Kind::Reject)
      return false;

    std::lock_guard lock(hub_->mutex);
    if (!hub_->has_server || hub_->generation != snapshot->generation)
      return false;
    if (decision.kind == AdmissionDecision::Kind::Accept && full_locked())
      return false;
    local_id_ = hub_->next_peer_id++;
    inbox = std::make_shared<LocalHub::Inbox>();
    server_ = false;
    open_ = true;
    if (decision.kind == AdmissionDecision::Kind::Park) {
      hub_->parked[local_id_] = {inbox, decision.user_data};
    } else {
      hub_->inboxes[local_id_] = inbox;
      if (decision.user_data.has_value())
        hub_->user_data[local_id_] = decision.user_data;
      // Under the hub lock: announcing after it could queue Connected
      // behind the Disconnected of a server that closed meanwhile.
      announce_connected_locked(local_id_, decision.user_data);
    }
    return true;
  }

  void set_admission_policy(AdmissionPolicy policy) override {
    Transport::set_admission_policy(std::move(policy));
    if (hub_ && server_) {
      std::lock_guard lock(hub_->mutex);
      hub_->admission_policy = admission_policy;
    }
  }

  [[nodiscard]] std::size_t parked_admissions() const override {
    if (!hub_ || !server_)
      return 0;
    std::lock_guard lock(hub_->mutex);
    return hub_->parked.size();
  }

  void retry_parked_admissions() override {
    if (!hub_ || !server_ || !open_)
      return;
    std::map<PeerId, LocalHub::Parked> waiting;
    {
      std::lock_guard lock(hub_->mutex);
      waiting = hub_->parked;
    }
    for (const auto &[peer, held] : waiting) {
      const auto snapshot = admission_snapshot();
      if (!snapshot)
        return;
      const AdmissionDecision decision =
          detail::evaluate_admission(snapshot->policy, snapshot->request);
      if (decision.kind == AdmissionDecision::Kind::Park)
        continue;
      std::lock_guard lock(hub_->mutex);
      if (!hub_->has_server || hub_->generation != snapshot->generation)
        return;
      if (!hub_->parked.erase(peer))
        continue;
      if (decision.kind == AdmissionDecision::Kind::Accept && full_locked()) {
        end_parked(held.inbox, DisconnectReason::ServerFull);
      } else if (decision.kind == AdmissionDecision::Kind::Accept) {
        hub_->inboxes[peer] = held.inbox;
        const std::any data = decision.user_data.has_value()
                                  ? decision.user_data
                                  : held.user_data;
        if (data.has_value())
          hub_->user_data[peer] = data;
        announce_connected_locked(peer, data);
      } else {
        end_parked(held.inbox, DisconnectReason::Rejected);
      }
    }
  }

  [[nodiscard]] std::any peer_user_data(PeerId peer) const override {
    if (!hub_ || !server_)
      return {};
    std::lock_guard lock(hub_->mutex);
    const auto it = hub_->user_data.find(peer);
    return it == hub_->user_data.end() ? std::any{} : it->second;
  }

  bool set_peer_user_data(PeerId peer, std::any data) override {
    if (!hub_ || !server_ || !open_)
      return false;
    std::lock_guard lock(hub_->mutex);
    if (!hub_->inboxes.contains(peer) || peer == kServerPeer)
      return false;
    if (data.has_value())
      hub_->user_data[peer] = std::move(data);
    else
      hub_->user_data.erase(peer);
    return true;
  }

  void close() override {
    if (!open_ || !hub_)
      return;
    const PeerId closing = local_id_;
    const bool was_server = server_;
    open_ = false;
    std::vector<std::shared_ptr<LocalHub::Inbox>> orphaned;
    bool was_parked = false;
    {
      std::lock_guard lock(hub_->mutex);
      if (was_server) {
        hub_->has_server = false;
        hub_->admission_policy = {};
        hub_->max_peers = 0;
        hub_->user_data.clear();
        ++hub_->generation;
        // Clients go too. Leaving them in the hub let the next server
        // inherit peers it never accepted, who could still send to it.
        for (const auto &[peer, held] : hub_->inboxes)
          if (peer != kServerPeer)
            orphaned.push_back(held);
        for (const auto &[peer, held] : hub_->parked) {
          (void)peer;
          orphaned.push_back(held.inbox);
        }
        hub_->inboxes.clear();
        hub_->parked.clear();
      } else {
        hub_->inboxes.erase(closing);
        hub_->user_data.erase(closing);
        was_parked = hub_->parked.erase(closing);
      }
    }
    for (const auto &held : orphaned)
      end_parked(held, DisconnectReason::ClosedByPeer);
    bool announce = !was_parked;
    if (inbox) {
      std::lock_guard lock(inbox->mutex);
      announce = announce && !inbox->removed;
    }
    if (announce && !was_server)
      notify_all(Disconnected{closing, DisconnectReason::ClosedByPeer},
                 closing);
    inbox.reset();
    local_id_ = kInvalidPeer;
    server_ = false;
  }

  bool disconnect(PeerId peer) override {
    if (!open_ || !hub_ || peer == local_id_)
      return false;
    if (!server_) {
      // A client can only leave. Without this it could drop another
      // client, or the server's inbox out from under a live server.
      if (peer != kServerPeer)
        return false;
      std::shared_ptr<LocalHub::Inbox> host;
      {
        std::lock_guard lock(hub_->mutex);
        const bool seated = hub_->inboxes.erase(local_id_) != 0;
        hub_->user_data.erase(local_id_);
        if (!seated && hub_->parked.erase(local_id_) == 0)
          return false;
        if (seated) {
          const auto it = hub_->inboxes.find(kServerPeer);
          if (it != hub_->inboxes.end())
            host = it->second;
        }
      }
      if (host) {
        std::lock_guard lock(host->mutex);
        host->events.emplace_back(
            Disconnected{local_id_, DisconnectReason::ClosedByPeer});
      }
      if (inbox) {
        std::lock_guard lock(inbox->mutex);
        inbox->removed = true;
        inbox->events.emplace_back(
            Disconnected{kServerPeer, DisconnectReason::LocalClose});
      }
      return true;
    }
    std::shared_ptr<LocalHub::Inbox> dropped;
    {
      std::lock_guard lock(hub_->mutex);
      auto it = hub_->inboxes.find(peer);
      if (it == hub_->inboxes.end() || peer == kServerPeer)
        return false;
      dropped = it->second;
      hub_->inboxes.erase(it);
      hub_->user_data.erase(peer);
    }
    // Mirror a socket close: this endpoint and the dropped peer both
    // observe the disconnect. The dropped peer keeps its inbox object,
    // so the event is still deliverable after hub removal.
    {
      std::lock_guard lock(dropped->mutex);
      dropped->removed = true;
      dropped->events.emplace_back(
          Disconnected{local_id_, DisconnectReason::ClosedByPeer});
    }
    if (inbox) {
      std::lock_guard lock(inbox->mutex);
      inbox->events.emplace_back(
          Disconnected{peer, DisconnectReason::LocalClose});
    }
    return true;
  }

  bool send(PeerId to, std::span<const std::byte> payload,
            Channel channel) override {
    if (!open_ || to == kInvalidPeer || to == local_id_)
      return false;
    {
      std::lock_guard lock(hub_->mutex);
      if (!hub_->inboxes.contains(local_id_))
        return false;
    }
    Packet packet;
    packet.from = local_id_;
    packet.payload.assign(payload.begin(), payload.end());
    packet.channel = channel;
    return push_to(to, Event{std::move(packet)});
  }

  bool broadcast(std::span<const std::byte> payload,
                 Channel channel) override {
    if (!open_)
      return false;
    bool sent = false;
    for (PeerId peer : peer_ids()) {
      if (peer != local_id_)
        sent = send(peer, payload, channel) || sent;
    }
    return sent;
  }

  std::optional<Event> poll() override {
    if (!inbox)
      return std::nullopt;
    std::lock_guard lock(inbox->mutex);
    if (inbox->events.empty())
      return std::nullopt;
    Event event = std::move(inbox->events.front());
    inbox->events.pop_front();
    return event;
  }

  [[nodiscard]] PeerId local_peer_id() const override { return local_id_; }
  [[nodiscard]] bool is_server() const override { return server_; }
  [[nodiscard]] bool is_open() const override { return open_; }

  [[nodiscard]] std::optional<ConnectionStats>
  connection_stats(PeerId peer) const override {
    if (!open_ || !hub_ || peer == local_id_)
      return std::nullopt;
    std::lock_guard lock(hub_->mutex);
    if (!hub_->inboxes.contains(peer))
      return std::nullopt;
    ConnectionStats stats;
    stats.ping_ms = 0;
    stats.quality_local = 1.f;
    stats.quality_remote = 1.f;
    stats.jitter_us = 0;
    return stats;
  }

private:
  struct AdmissionSnapshot {
    AdmissionPolicy policy;
    AdmissionRequest request;
    std::uint64_t generation = 0;
  };
  // Policy and request under the lock; the policy itself runs unlocked.
  std::optional<AdmissionSnapshot> admission_snapshot() {
    std::lock_guard lock(hub_->mutex);
    if (!hub_->has_server)
      return std::nullopt;
    AdmissionRequest request;
    request.in_process = true;
    request.listen_port = hub_->listen_port;
    request.connected_peers =
        hub_->inboxes.empty() ? 0 : hub_->inboxes.size() - 1;
    request.max_peers = hub_->max_peers;
    request.parked_peers = hub_->parked.size();
    return AdmissionSnapshot{hub_->admission_policy, request,
                             hub_->generation};
  }
  bool full_locked() const {
    return hub_->max_peers && hub_->inboxes.size() - 1 >= hub_->max_peers;
  }
  // Hub lock held, both inboxes present.
  void announce_connected_locked(PeerId peer, const std::any &data) {
    for (const auto &[to, event] :
         {std::pair{kServerPeer, Event{Connected{peer, data}}},
          std::pair{peer, Event{Connected{kServerPeer}}}}) {
      const auto &held = hub_->inboxes.at(to);
      std::lock_guard lock(held->mutex);
      held->events.push_back(event);
    }
  }
  static void end_parked(const std::shared_ptr<LocalHub::Inbox> &inbox,
                         DisconnectReason reason) {
    std::lock_guard lock(inbox->mutex);
    inbox->removed = true;
    inbox->events.emplace_back(Disconnected{kServerPeer, reason});
  }
  bool push_to(PeerId to, Event event) {
    std::shared_ptr<LocalHub::Inbox> inbox;
    {
      std::lock_guard lock(hub_->mutex);
      auto it = hub_->inboxes.find(to);
      if (it == hub_->inboxes.end())
        return false;
      inbox = it->second;
    }
    std::lock_guard lock(inbox->mutex);
    inbox->events.push_back(std::move(event));
    return true;
  }

  void notify_all(Event event, PeerId except) {
    for (PeerId peer : peer_ids()) {
      if (peer != except)
        push_to(peer, event);
    }
  }

  std::vector<PeerId> peer_ids() {
    std::vector<PeerId> out;
    std::lock_guard lock(hub_->mutex);
    out.reserve(hub_->inboxes.size());
    for (const auto &[peer, _] : hub_->inboxes)
      out.push_back(peer);
    return out;
  }

  std::shared_ptr<LocalHub> hub_;
  std::shared_ptr<LocalHub::Inbox> inbox;
  std::size_t max_peers_ = 0;
  PeerId local_id_ = kInvalidPeer;
  bool server_ = false;
  bool open_ = false;
};

} // namespace afterhours::online
