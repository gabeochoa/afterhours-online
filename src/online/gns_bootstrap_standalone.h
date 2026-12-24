#pragma once

// The standalone GameNetworkingSockets bootstrap. Included by gns.cpp
// only, after it defines STEAMNETWORKINGSOCKETS_STANDALONELIB, and the
// only file that names the standalone init, accessor, or utils.

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets.h>

#include <cstdio>

#include "networking_bootstrap.h"

namespace afterhours::online::detail {

ISteamNetworkingSockets *bootstrap_acquire() {
  SteamDatagramErrMsg err;
  if (!GameNetworkingSockets_Init(nullptr, err)) {
    std::fprintf(stderr, "[gns] init failed: %s\n", err);
    return nullptr;
  }
  ISteamNetworkingSockets *iface = SteamNetworkingSockets_LibV12();
  if (iface == nullptr) {
    GameNetworkingSockets_Kill();
    return nullptr;
  }
  if (auto *utils = SteamNetworkingUtils_LibV4()) {
    utils->SetDebugOutputFunction(
        k_ESteamNetworkingSocketsDebugOutputType_Warning,
        [](ESteamNetworkingSocketsDebugOutputType, const char *msg) {
          std::fprintf(stderr, "[gns] %s\n", msg);
        });
  }
  return iface;
}

void bootstrap_release() { GameNetworkingSockets_Kill(); }

} // namespace afterhours::online::detail
