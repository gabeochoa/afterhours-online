#pragma once

// Who starts the networking library, and which accessor hands it over.
//
// This is the whole seam between standalone GameNetworkingSockets and a
// future Steamworks backend (OG-09 / gaps item 8). The connection logic
// in gns_impl.h -- listen, accept, poll groups, messages, reasons -- is
// the same code either way, because Steam's networking sockets are the
// same interface. What differs is only this:
//
// - standalone: GameNetworkingSockets_Init, the LibV12 accessor, the
//   utils debug callback, GameNetworkingSockets_Kill
//   (gns_bootstrap_standalone.h, included by gns.cpp)
// - Steamworks, later: SteamAPI is already initialised by the game,
//   SteamNetworkingSockets() is the accessor, and shutdown belongs to
//   whoever started Steam, so release does almost nothing
//
// Each backend translation unit defines these two functions exactly
// once. The impl owns the endpoint refcount and calls acquire on the
// first endpoint and release after the last, always under the backend
// lock, so a bootstrap needs no thread safety of its own.
//
// The vendored headers under vendor/gns define the standalone macro
// themselves, so a Steamworks TU includes the SDK's interface headers
// instead; gns_impl.h asks only for the interface headers by name.
//
// Steamworks itself is not this change. There is no steam.cpp, no SDK,
// and no lobby code; there is a seam that a fake can stand in, which is
// what tests/gns_fake_bootstrap_test.cpp does.

class ISteamNetworkingSockets;

namespace afterhours::online::detail {

// The interface, or nullptr if this backend cannot start. Called once,
// for the first endpoint; a nullptr is not retried until the next
// first endpoint.
ISteamNetworkingSockets *bootstrap_acquire();

// After the last endpoint. Never called for a failed acquire.
void bootstrap_release();

} // namespace afterhours::online::detail
