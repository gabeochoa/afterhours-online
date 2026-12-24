// OG-06: names become addresses, or say why not.
//   clang++ -std=c++23 -Wall -Wextra -Wpedantic -Werror \
//     tests/online_resolve_test.cpp -o online-resolve-test
// localhost is the only name this asks the OS about: a test that needs
// the internet is a test that fails in a tunnel.
#include "../src/online/resolve.h"

#include <cstdio>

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
  const auto v4 = resolve_host("192.168.1.20", 7777);
  check(v4.ok() && v4.addresses.size() == 1 &&
            v4.addresses[0].address == "192.168.1.20" &&
            v4.addresses[0].port == 7777 && !v4.addresses[0].ipv6,
        "an IPv4 literal never touches DNS");
  const auto v6 = resolve_host("::1", 7777);
  check(v6.ok() && v6.addresses[0].ipv6, "an IPv6 literal");
  const auto bracketed = resolve_host("[::1]", 7777);
  check(bracketed.ok() && bracketed.addresses[0].address == "::1",
        "brackets are syntax, not part of the address");
  check(!resolve_host("192.168.1.20", 7777, AddressFamilyPolicy::IPv6Only)
             .ok(),
        "a literal of the wrong family is an error, not a substitution");
  check(!resolve_host("::1", 7777, AddressFamilyPolicy::IPv4Only).ok(),
        "in both directions");
  check(!resolve_host("", 7777).ok() && !resolve_host("localhost", 0).ok(),
        "empty host and port 0 are answers");

  const auto local = resolve_host("localhost", 7777);
  std::printf("  localhost:");
  for (const auto &address : local.addresses)
    std::printf(" %s%s", address.address.c_str(), address.ipv6 ? " (v6)" : "");
  std::printf("\n");
  check(local.ok(), "localhost resolves");
  check(local.ok() && !local.addresses[0].ipv6,
        "IPv4 first by default, where LAN hosting lives");
  for (const auto &address : local.addresses)
    check(address.port == 7777, "every address carries the port");

  const auto v6_first =
      resolve_host("localhost", 7777, AddressFamilyPolicy::PreferIPv6);
  check(v6_first.ok(), "preferring IPv6 still resolves");
  if (v6_first.addresses.size() > 1)
    check(v6_first.addresses[0].ipv6, "and puts IPv6 first");
  const auto only_v4 =
      resolve_host("localhost", 7777, AddressFamilyPolicy::IPv4Only);
  check(only_v4.ok() &&
            [&] {
              for (const auto &a : only_v4.addresses)
                if (a.ipv6)
                  return false;
              return true;
            }(),
        "IPv4 only means only");

  const auto missing = resolve_host("no-such-host.afterhours.invalid", 7777);
  std::printf("  missing: %s\n", missing.error.c_str());
  check(!missing.ok() &&
            missing.error.find("no-such-host.afterhours.invalid") !=
                std::string::npos,
        "a name that does not exist says which name");

  const auto parsed = parse_endpoint("localhost:7777", 1);
  check(parsed && resolve_endpoint(*parsed).ok(),
        "parser and resolver compose");
  const auto parsed_v6 = parse_endpoint("[::1]:7777", 1);
  check(parsed_v6 && resolve_endpoint(*parsed_v6).addresses[0].ipv6,
        "including bracketed IPv6");

  std::printf("online_resolve_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures > 0 ? 1 : 0;
}
