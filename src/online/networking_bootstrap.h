#pragma once

// Backend TU defines these; impl refcounts and calls under lock.
// Vendored headers define STANDALONELIB; Steamworks uses SDK headers.

class ISteamNetworkingSockets;

namespace afterhours::online::detail {

ISteamNetworkingSockets *bootstrap_acquire(); // nullptr = cannot start
void bootstrap_release();                     // never after a failed acquire

}
