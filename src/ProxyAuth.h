#pragma once

#include "RedirectPolicy.h"
#include "StringUtil.h"

#include <algorithm>
#include <string>

namespace dispatcharr
{
// The only recipients are the configured reverse proxy and its TLS WebSocket upgrade.
// The header is never a Kodi URL option.
struct ProxyAuth
{
  std::string name;
  std::string value;

  // Remote transport protections apply with or without the optional proxy header.
  bool standardLogin = false;

  bool UsesHeader() const
  {
    return !standardLogin && (!name.empty() || !value.empty());
  }

  bool Enabled() const
  {
    return standardLogin || UsesHeader();
  }

  bool Valid() const
  {
    if (!UsesHeader())
      return name.empty() && value.empty();
    // Restrict custom names to extension headers. Do not let the credential
    // override routing information, protocol negotiation or API credentials.
    const std::string lower = ToLower(name);
    if (name.size() < 3 || name.size() > 64 || lower.rfind("x-", 0) != 0 || lower == "x-api-key" ||
        lower == "x-real-ip" || lower.rfind("x-forwarded", 0) == 0 || lower.rfind("x-original", 0) == 0 ||
        lower.rfind("x-http-method", 0) == 0 || lower.rfind("x-rewrite", 0) == 0 || lower.rfind("x-accel", 0) == 0)
      return false;
    return name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") ==
               std::string::npos &&
           !value.empty() && value.size() <= 1024 &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 33 && c <= 126; });
  }

  std::string Header() const
  {
    return UsesHeader() && Valid() ? name + ": " + value : std::string();
  }
};

inline bool SafeProxyUrl(const std::string& url, const std::string& origin)
{
  // Validate the authority as well as comparing it. Curl and the URL syntax
  // Kodi accepts must never get to reinterpret an ambiguous destination.
  if (origin.rfind("https://", 0) != 0 || !IsSameOrigin(url, origin) ||
      url.find_first_of("\\|#") != std::string::npos ||
      std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c == 127; }))
    return false;
  const auto end = url.find_first_of("/?", 8);
  const auto authority = url.substr(8, end - 8);
  return !authority.empty() && authority.back() != ':' &&
         authority.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.[]:") ==
             std::string::npos;
}
} // namespace dispatcharr
