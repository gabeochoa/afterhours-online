// OG-09: a fake bootstrap stands where Steamworks will.
//
//   clang++ -std=c++23 -Wall -Wextra -Wpedantic -Werror \
//     -Ivendor/gns/include tests/gns_fake_bootstrap_test.cpp \
//     -o gns-fake-bootstrap-test
//
// Note what is not on that line: libGameNetworkingSockets_s.a, protobuf,
// or OpenSSL. If the connection logic ever names the standalone init or
// accessor again, this stops linking, which is the check. The fake
// interface pointer is never dereferenced; acquisition and refcounting
// are what is under test, not Valve's vtable.

#include "../src/online/networking_bootstrap.h"

#include <cstdio>

namespace {
int acquires = 0;
int releases = 0;
bool fail_next = false;
int fake_interface = 0;
} // namespace

namespace afterhours::online::detail {

ISteamNetworkingSockets *bootstrap_acquire() {
  acquires++;
  if (fail_next) {
    fail_next = false;
    return nullptr;
  }
  return reinterpret_cast<ISteamNetworkingSockets *>(&fake_interface);
}

void bootstrap_release() { releases++; }

} // namespace afterhours::online::detail

#include "../src/online/gns_impl.h"

using namespace afterhours::online;

static int checks = 0;
static int failures = 0;
static void check(bool cond, const char *what) {
  ++checks;
  if (!cond) {
    ++failures;
    std::printf("  FAIL: %s\n", what);
  }
}

int main() {
  std::lock_guard lock(detail::gns_mutex());

  fail_next = true;
  check(!detail::gns_acquire(), "a backend that cannot start says so");
  check(acquires == 1 && releases == 0,
        "and release is never called for a failed acquire");
  check(detail::gns_refcount() == 0 && detail::gns_iface() == nullptr,
        "with no refcount left behind to poison the next attempt");

  check(detail::gns_acquire(), "the next first endpoint retries");
  check(detail::gns_acquire() && detail::gns_acquire(),
        "more endpoints share it");
  check(acquires == 2, "the bootstrap ran once for three endpoints");
  check(detail::gns_iface() != nullptr, "and the interface is the fake's");

  detail::gns_release();
  detail::gns_release();
  check(releases == 0, "not shut down under a live endpoint");
  detail::gns_release();
  check(releases == 1 && detail::gns_iface() == nullptr,
        "shut down exactly after the last");

  std::printf("gns_fake_bootstrap_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures > 0 ? 1 : 0;
}
