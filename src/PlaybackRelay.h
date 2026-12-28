#pragma once

#include "ProxyAuth.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace dispatcharr
{
// A playback URL is a temporary index into an in-memory table. Only the addon
// chooses the upstream URL. Kodi and ffmpegdirect never see the proxy header.
class PlaybackRelay
{
public:
  PlaybackRelay(std::string origin, ProxyAuth proxy, int timeoutSeconds, std::function<void()> onRedirect);
  ~PlaybackRelay();
  PlaybackRelay(const PlaybackRelay&) = delete;
  PlaybackRelay& operator=(const PlaybackRelay&) = delete;

  std::string Register(const std::string& url);
  void Stop();

private:
  struct Server;
  std::unique_ptr<Server> m_server;
};

namespace relay
{
struct Request
{
  std::string id;
  std::string range;
  bool head = false;
};
bool ParseRequest(const std::string& message, const std::string& host, Request& request);
bool AllowedMedia(const std::string& url, const std::string& origin);
} // namespace relay
} // namespace dispatcharr
