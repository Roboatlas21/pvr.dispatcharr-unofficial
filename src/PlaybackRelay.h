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
  // Only artwork is restorable. The caller supplies profile storage, never a playback URL or credentials.
  struct ArtworkStore
  {
    std::string previous;
    std::function<bool(const std::string&)> save;
  };

  // Check an interrupted cache write before replacing the last saved copy.
  static bool ValidArtworkSnapshot(const std::string& origin, const std::string& saved);

  // A separate clock for route retention allows a pause to be simulated without changing I/O deadlines.
  using RouteClock = std::chrono::steady_clock::time_point (*)();
  using LiveResolver = std::function<std::string(int)>;
  PlaybackRelay(std::string origin, ProxyAuth proxy, int timeoutSeconds, std::function<void()> onRedirect,
                RouteClock routeClock = std::chrono::steady_clock::now, ArtworkStore artwork = {},
                LiveResolver liveResolver = {});
  ~PlaybackRelay();
  PlaybackRelay(const PlaybackRelay&) = delete;
  PlaybackRelay& operator=(const PlaybackRelay&) = delete;

  std::string Register(const std::string& url);
  // Store just the channel ID. Only the worker resolves it to an authenticated URL.
  std::string RegisterXtream(int channelId);
  // Only the configured server's logo cache gets an authenticated artwork route.
  std::string ArtworkForKodi(const std::string& url);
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
