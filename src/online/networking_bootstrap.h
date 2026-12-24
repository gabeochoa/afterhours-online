#pragma once

// The standalone/Steamworks seam: each backend TU defines these once.
// The impl refcounts endpoints and calls them under the backend lock.
// Vendored GNS headers define the standalone macro, so a Steamworks TU
// includes the SDK interface headers instead.

class ISteamNetworkingSockets;

namespace afterhours::online::detail {

ISteamNetworkingSockets *bootstrap_acquire(); // nullptr = cannot start
void bootstrap_release();                     // never after a failed acquire

} // namespace afterhours::online::detail
