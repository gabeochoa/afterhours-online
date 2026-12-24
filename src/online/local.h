#pragma once

// In-process transport. It gives games and tests the same server/client
// topology as a socket backend without sockets, threads, ports, or timing.

#include <algorithm>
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
    PeerId peer = kInvalidPeer;
    std::shared_ptr<Inbox> inbox;
    std::any user_data;
  };

  mutable std::mutex mutex;
  std::map<PeerId, std::shared_ptr<Inbox>> inboxes;
  // Connected in every sense except the one that matters: no inbox in
  // the hub, so nobody can send to them and they have seen no event.
  std::vector<Parked> parked;
  AdmissionPolicy admission_policy;
  std::size_t max_peers = 0; // the listening endpoint's; 0 is uncapped
  std::map<PeerId, std::any> user_data; // the server's, by connected peer
  std::uint16_t listen_port = 0;
  PeerId next_peer_id = kFirstRemotePeer;
  bool has_server = false;
};

class LocalTransport final : public Transport {
public:
  // max_peers means what it means on GnsTransport, with one deliberate
  // difference: 0, the default, is uncapped. In-process topology is
  // what existing games and tests built on, and a cap appearing under
  // them would be a behaviour change nobody asked for; a server that
  // wants the socket backend's contract in its tests asks for a number.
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
    local_id_ = kServerPeer;
    server_ = true;
    open_ = true;
    return true;
  }

  bool connect(std::string_view, std::uint16_t) override {
    if (!hub_ || open_)
      return false;
    // The policy is game code, so it runs with no hub lock held: a
    // policy that asks the transport a question must not deadlock on
    // the connection it is deciding.
    AdmissionPolicy policy;
    AdmissionRequest request;
    request.in_process = true;
    {
      std::lock_guard lock(hub_->mutex);
      if (!hub_->has_server)
        return false;
      // Capacity first, as on GNS: a policy cannot overfill a server,
      // and is not asked about a connection there is no room for.
      if (hub_->max_peers != 0 && hub_->inboxes.size() - 1 >= hub_->max_peers)
        return false;
      policy = hub_->admission_policy;
      request.listen_port = hub_->listen_port;
      request.connected_peers =
          hub_->inboxes.empty() ? 0 : hub_->inboxes.size() - 1;
      request.max_peers = hub_->max_peers;
    }
    const AdmissionDecision decision =
        detail::evaluate_admission(policy, request);
    if (decision.kind == AdmissionDecision::Kind::Reject)
      return false;

    PeerId assigned = kInvalidPeer;
    {
      std::lock_guard lock(hub_->mutex);
      if (!hub_->has_server)
        return false; // the server left while its policy was thinking
      if (decision.kind == AdmissionDecision::Kind::Accept &&
          hub_->max_peers != 0 && hub_->inboxes.size() - 1 >= hub_->max_peers)
        return false; // somebody else took the last slot meanwhile
      assigned = hub_->next_peer_id++;
      inbox = std::make_shared<LocalHub::Inbox>();
      if (decision.kind == AdmissionDecision::Kind::Park)
        hub_->parked.push_back(
            LocalHub::Parked{assigned, inbox, decision.user_data});
      else {
        hub_->inboxes[assigned] = inbox;
        if (decision.user_data.has_value())
          hub_->user_data[assigned] = decision.user_data;
      }
    }
    local_id_ = assigned;
    server_ = false;
    open_ = true;
    if (decision.kind == AdmissionDecision::Kind::Accept) {
      push_to(kServerPeer, Connected{assigned, decision.user_data});
      push_to(assigned, Connected{kServerPeer});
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
    std::vector<LocalHub::Parked> waiting;
    {
      std::lock_guard lock(hub_->mutex);
      waiting = hub_->parked;
    }
    for (const LocalHub::Parked &candidate : waiting) {
      AdmissionPolicy policy;
      AdmissionRequest request;
      request.in_process = true;
      {
        std::lock_guard lock(hub_->mutex);
        policy = hub_->admission_policy;
        request.listen_port = hub_->listen_port;
        request.connected_peers =
            hub_->inboxes.empty() ? 0 : hub_->inboxes.size() - 1;
        request.max_peers = hub_->max_peers;
      }
      AdmissionDecision decision =
          detail::evaluate_admission(policy, request);
      if (decision.kind == AdmissionDecision::Kind::Park)
        continue;
      bool still_parked = false;
      {
        std::lock_guard lock(hub_->mutex);
        const auto it = std::find_if(
            hub_->parked.begin(), hub_->parked.end(),
            [&](const LocalHub::Parked &parked) {
              return parked.peer == candidate.peer;
            });
        if (it != hub_->parked.end()) {
          still_parked = true;
          hub_->parked.erase(it);
          // However welcome somebody is, the policy cannot overfill
          // the server: a parked accept into a full server is a
          // capacity refusal, exactly as on GNS.
          if (decision.kind == AdmissionDecision::Kind::Accept &&
              hub_->max_peers != 0 &&
              hub_->inboxes.size() - 1 >= hub_->max_peers)
            decision = AdmissionDecision::reject("server full");
          if (decision.kind == AdmissionDecision::Kind::Accept) {
            hub_->inboxes[candidate.peer] = candidate.inbox;
            if (!decision.user_data.has_value())
              decision.user_data = candidate.user_data;
            if (decision.user_data.has_value())
              hub_->user_data[candidate.peer] = decision.user_data;
          }
        }
      }
      if (!still_parked)
        continue; // they gave up while the policy was thinking
      if (decision.kind == AdmissionDecision::Kind::Accept) {
        push_to(kServerPeer, Connected{candidate.peer, decision.user_data});
        push_to(candidate.peer, Connected{kServerPeer});
      } else {
        std::lock_guard lock(candidate.inbox->mutex);
        candidate.inbox->removed = true;
        candidate.inbox->events.emplace_back(
            Disconnected{kServerPeer, DisconnectReason::Rejected});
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
    std::vector<LocalHub::Parked> orphaned;
    bool was_parked = false;
    {
      std::lock_guard lock(hub_->mutex);
      hub_->inboxes.erase(closing);
      hub_->user_data.erase(closing);
      const auto it = std::find_if(
          hub_->parked.begin(), hub_->parked.end(),
          [&](const LocalHub::Parked &parked) { return parked.peer == closing; });
      if (it != hub_->parked.end()) {
        was_parked = true;
        hub_->parked.erase(it);
      }
      if (was_server) {
        hub_->has_server = false;
        hub_->admission_policy = {};
        hub_->max_peers = 0;
        hub_->user_data.clear();
        orphaned = std::move(hub_->parked);
        hub_->parked.clear();
      }
    }
    // A parked client of a closing server gets an ending, not silence.
    for (const LocalHub::Parked &parked : orphaned) {
      std::lock_guard lock(parked.inbox->mutex);
      parked.inbox->removed = true;
      parked.inbox->events.emplace_back(
          Disconnected{kServerPeer, DisconnectReason::ClosedByPeer});
    }
    bool announce = !was_parked;
    if (inbox) {
      std::lock_guard lock(inbox->mutex);
      announce = announce && !inbox->removed;
    }
    if (announce)
      notify_all(Disconnected{closing, DisconnectReason::ClosedByPeer},
                 closing);
    inbox.reset();
    local_id_ = kInvalidPeer;
    server_ = false;
  }
  bool disconnect(PeerId peer) override {
    if (!open_ || !hub_ || peer == local_id_)
      return false;
    std::shared_ptr<LocalHub::Inbox> dropped;
    {
      std::lock_guard lock(hub_->mutex);
      auto it = hub_->inboxes.find(peer);
      if (it == hub_->inboxes.end())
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
      // A parked endpoint is not in the hub, and a dropped one left it.
      // Neither gets to keep talking because it still holds an inbox.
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
