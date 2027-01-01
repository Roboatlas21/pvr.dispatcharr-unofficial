#include "PlaybackRelay.h"
#include "SocketWait.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace dispatcharr
{
using namespace std::chrono_literals;

namespace
{
using Clock = std::chrono::steady_clock;
using Socket = curl_socket_t;
constexpr auto kLogos = "/api/channels/logos/";
constexpr size_t kMaxLogos = 20000;
constexpr auto kCatchup = "/proxy/catchup/";

std::string Trim(const std::string& text)
{
  auto start = text.find_first_not_of(" \t");
  return start == std::string::npos ? "" : text.substr(start, text.find_last_not_of(" \t") - start + 1);
}

// Connection can occur more than once and can name fields that arrived earlier.
// Consume each list immediately, retaining only decisions about fields we forward.
template <typename Visit> void VisitConnectionOptions(const std::string& value, Visit visit)
{
  size_t start = 0;
  while (start < value.size())
  {
    const auto end = value.find(',', start);
    const auto option = Trim(value.substr(start, end - start));
    if (!option.empty())
      visit(ToLower(option));
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
}

bool SingleRange(const std::string& range)
{
  const auto dash = range.find('-');
  return range.size() > 1 && range.size() <= 41 && dash != std::string::npos &&
         range.find('-', dash + 1) == std::string::npos && range.find_first_not_of("0123456789-") == std::string::npos;
}

std::string NewId()
{
  unsigned char bytes[16];
#ifdef _WIN32
  if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
#else
  if (!std::ifstream("/dev/urandom", std::ios::binary).read(reinterpret_cast<char*>(bytes), sizeof(bytes)))
#endif
    throw std::runtime_error("Cannot obtain playback session randomness");
  static constexpr char hex[] = "0123456789abcdef";
  std::string id;
  for (unsigned char b : bytes)
  {
    id += hex[b >> 4];
    id += hex[b & 15];
  }
  return id;
}

void CloseSocket(Socket s)
{
  if (s == CURL_SOCKET_BAD)
    return;
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
}

bool Nonblocking(Socket s)
{
#ifdef _WIN32
  u_long on = 1;
  return ioctlsocket(s, FIONBIO, &on) == 0;
#else
#ifdef SO_NOSIGPIPE
  int on = 1;
  if (setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) != 0)
    return false;
#endif
  return fcntl(s, F_SETFD, FD_CLOEXEC) == 0 && fcntl(s, F_SETFL, O_NONBLOCK) == 0;
#endif
}

// Kodi can pause without closing its catch-up GET. Once the socket fills, let one
// reader hold its current curl chunk until resume, disconnect, replacement or shutdown.
// All other readers, headers and error responses keep the normal write deadline.
struct CatchupPause
{
  std::mutex& slot;
  std::function<bool()> stillCurrent;
};

bool Send(Socket s, const char* data, size_t len, const std::atomic<bool>& stop, const CatchupPause* pause = nullptr)
{
  const auto deadline = Clock::now() + 15s;
  std::unique_lock<std::mutex> held;
  while (len && !stop)
  {
    if (Clock::now() >= deadline)
    {
      if (!pause || !pause->stillCurrent() || WaitForSocketReady(s, false, 0ms) != 0)
        return false;
      if (!held.owns_lock())
      {
        held = std::unique_lock<std::mutex>(pause->slot, std::try_to_lock);
        if (!held.owns_lock())
          return false;
      }
    }
    const int ready = WaitForSocketReady(s, true, 200ms);
    if (ready < 0)
      return false;
    if (!ready)
      continue;
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    auto sent = send(s, data, static_cast<int>(len), flags);
    if (sent < 0)
    {
#ifdef _WIN32
      const int err = WSAGetLastError();
      if (err == WSAEWOULDBLOCK || err == WSAEINTR)
        continue;
#else
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        continue;
#endif
      return false;
    }
    if (sent == 0)
      return false;
    data += sent;
    len -= sent;
  }
  return len == 0;
}

struct Transfer
{
  Socket socket;
  const std::atomic<bool>& stop;
  CURL* curl;
  bool head;
  const CatchupPause& pause;
  bool started = false;
  bool closeDelimited = false;
  size_t discarded = 0;
  // Only these bounded, validated fields can be sent to the player. Removing a
  // key discards any saved value and prevents a later header from restoring it.
  std::map<std::string, std::string> responseFields;

  void BeginResponse()
  {
    responseFields = {{"accept-ranges", {}}, {"content-length", {}}, {"content-range", {}}, {"content-type", {}}};
  }

  bool Reply(long status)
  {
    if (started)
      return true;
    started = true;
    std::string reply = "HTTP/1.1 " + std::to_string(status) + " " +
                        (status == 200   ? "OK"
                         : status == 206 ? "Partial Content"
                                         : "Error") +
                        "\r\nConnection: close\r\nCache-Control: no-store\r\n";
    if (status == 200 || status == 206 || status == 416)
    {
      const bool emptyRangeError = status == 416 && !head;
      // Track the framing actually sent to Kodi. A Connection option can remove the upstream length.
      closeDelimited = !head && !emptyRangeError;
      for (const auto& [name, value] : responseFields)
      {
        if (value.empty() || (emptyRangeError && name == "content-length"))
          continue;
        if (name == "content-length")
          closeDelimited = false;
        reply += name + ": " + value + "\r\n";
      }
      // This length describes our own empty response, independent of the upstream body.
      if (emptyRangeError)
        reply += "Content-Length: 0\r\n";
    }
    reply += "\r\n";
    return Send(socket, reply.data(), reply.size(), stop);
  }

  // Reconstruct only media metadata. Never forward Location, Set-Cookie,
  // authentication challenges, raw errors or arbitrary upstream headers.
  static size_t Header(char* data, size_t size, size_t count, void* opaque) noexcept
  try
  {
    auto& t = *static_cast<Transfer*>(opaque);
    const size_t len = size * count;
    std::string line(data, len);
    if (line.rfind("HTTP/", 0) == 0)
    {
      t.BeginResponse();
      return len;
    }
    if (line.empty() || line.back() != '\n')
      return len;
    line.pop_back();
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    const auto pos = line.find(':');
    if (pos == std::string::npos)
      return len;
    const auto name = ToLower(line.substr(0, pos));
    // Process the entire Connection list even when it exceeds the metadata length cap.
    if (Trim(name) == "connection")
    {
      VisitConnectionOptions(line.substr(pos + 1), [&](const std::string& option) { t.responseFields.erase(option); });
      return len;
    }
    auto field = t.responseFields.find(name);
    if (field == t.responseFields.end() || len > 256)
      return len;
    const auto value = Trim(line.substr(pos + 1));
    if (value.empty())
      return len;
    if ((name == "content-length" && value.find_first_not_of("0123456789") == std::string::npos) ||
        (name == "accept-ranges" && value == "bytes") ||
        (name == "content-range" && value.rfind("bytes ", 0) == 0 &&
         value.find_first_not_of("0123456789-/*", 6) == std::string::npos) ||
        (name == "content-type" &&
         value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/-+.") ==
             std::string::npos &&
         (value.rfind("video/", 0) == 0 || value.rfind("audio/", 0) == 0 || value.rfind("image/", 0) == 0 ||
          value == "application/octet-stream")))
      field->second = value;
    return len;
  }
  catch (...)
  {
    return 0;
  }

  static size_t Write(char* data, size_t size, size_t count, void* opaque) noexcept
  try
  {
    auto& t = *static_cast<Transfer*>(opaque);
    long status = 0;
    curl_easy_getinfo(t.curl, CURLINFO_RESPONSE_CODE, &status);
    // Finish small redirect responses so curl provides a resolved redirect URL.
    // Never pass their body or headers on to Kodi.
    if (status >= 300 && status < 400 && t.discarded + size * count <= 65536)
    {
      t.discarded += size * count;
      return size * count;
    }
    if (status != 200 && status != 206)
      return 0;
    if (!t.Reply(status) || !Send(t.socket, data, size * count, t.stop, &t.pause))
      return 0;
    return size * count;
  }
  catch (...)
  {
    return 0;
  }

  static int Progress(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
  {
    auto& t = *static_cast<Transfer*>(opaque);
    // One request per connection. Further input means disconnect or pipelining.
    return t.stop || WaitForSocketReady(t.socket, false, 0ms) != 0;
  }
};
} // namespace

bool relay::AllowedMedia(const std::string& url, const std::string& origin)
{
  if (!SafeProxyUrl(url, origin))
    return false;
  const auto pathAt = url.find_first_of("/?", 8);
  if (pathAt == std::string::npos || url[pathAt] != '/')
    return false;
  const auto path = url.substr(pathAt, url.find('?', pathAt) - pathAt);
  for (const std::string prefix : {"/proxy/ts/stream/", kCatchup, kLogos})
  {
    if (path.rfind(prefix, 0) != 0)
      continue;
    auto id = path.substr(prefix.size());
    if (prefix == kLogos)
    {
      if (id.size() <= 7 || id.substr(id.size() - 7) != "/cache/")
        return false;
      id.resize(id.size() - 7);
      return id.find_first_not_of("0123456789") == std::string::npos;
    }
    if (!id.empty() && id.back() == '/')
      id.pop_back();
    return !id.empty() && id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
                              std::string::npos;
  }
  return false;
}

bool relay::ParseRequest(const std::string& message, const std::string& host, Request& request)
{
  request = {};
  if (message.size() > 16384 || message.find("\r\n\r\n") == std::string::npos ||
      message.find("\r\n\r\n") + 4 != message.size() || message.find('\0') != std::string::npos)
    return false;
  const auto end = message.find("\r\n");
  const auto first = message.substr(0, end);
  const auto start = first.find(' ');
  const auto last = first.rfind(' ');
  if (start == last || (first.substr(last) != " HTTP/1.1" && first.substr(last) != " HTTP/1.0"))
    return false;
  request.head = first.substr(0, start) == "HEAD";
  if (!request.head && first.substr(0, start) != "GET")
    return false;
  const auto path = first.substr(start + 1, last - start - 1);
  // Kodi 22 RC1 can add a mimetype query to a probe. It is never sent upstream.
  if (path.empty() || path.front() != '/' || (path.size() != 33 && path.find("?mimetype=") != 33))
    return false;
  request.id = path.substr(1, 32);
  if (request.id.find_first_not_of("0123456789abcdef") != std::string::npos)
    return false;
  bool haveHost = false;
  bool localRange = false;
  for (size_t p = end + 2; p < message.size() - 2;)
  {
    const auto next = message.find("\r\n", p);
    const auto line = message.substr(p, next - p);
    p = next + 2;
    const auto colon = line.find(':');
    if (colon == std::string::npos || colon == 0 || line.find_first_of(" \t") < colon ||
        line.find_first_of("\r\n") != std::string::npos)
      return false;
    const auto name = ToLower(line.substr(0, colon));
    const auto value = Trim(line.substr(colon + 1));
    if (name == "host")
    {
      if (haveHost || value != host)
        return false;
      haveHost = true;
    }
    if (name == "origin" || name == "transfer-encoding" || (name == "content-length" && value != "0"))
      return false;
    if (name == "connection")
      VisitConnectionOptions(value, [&](const std::string& option) { localRange = localRange || option == "range"; });
    if (name == "range")
    {
      if (!request.range.empty() || value.rfind("bytes=", 0) != 0 || !SingleRange(value.substr(6)))
        return false;
      request.range = value.substr(6);
    }
  }
  // Keep Host, framing and duplicate checks independent of the forwarding decision.
  if (localRange)
    request.range.clear();
  return haveHost;
}

struct PlaybackRelay::Server
{
  const std::string origin;
  const ProxyAuth proxy;
  int timeout;
  std::function<void()> onRedirect;
  const LiveResolver resolveLive;
  std::string host;
  Socket listener = CURL_SOCKET_BAD;
  std::atomic<bool> stop{false};
  std::thread worker;
  std::mutex mutex;
  struct Route
  {
    std::string url;
    Clock::time_point lastUsed;
    bool logo;
    int channelId = 0;
    unsigned active = 0;
  };
  std::map<std::string, Route> routes;
  // Numeric Dispatcharr logo ID -> random local route ID. Restored entries the new guide no longer
  // references may be reclaimed at capacity. Playback routes never enter this index.
  std::map<std::string, std::string> logos;
  std::set<std::string> unclaimed;
  std::function<bool(const std::string&)> saveArtwork;
  std::atomic<bool> artworkDirty{false};
  unsigned short port = 0;
  // Kodi can pause, drop the connection and later seek with the same URL. Keep at most
  // one catch-up URL past the idle cutoff. Every read still requires a valid server session.
  std::string currentCatchup;
  std::mutex pausedReader;
  const RouteClock routeNow;

  Server(std::string base, ProxyAuth auth, int seconds, std::function<void()> notice, RouteClock clock,
         ArtworkStore artwork, LiveResolver resolver)
      : origin(std::move(base)), proxy(std::move(auth)), timeout(seconds), onRedirect(std::move(notice)),
        resolveLive(std::move(resolver)), saveArtwork(std::move(artwork.save)), routeNow(clock ? clock : Clock::now)
  {
    if (!proxy.Enabled() || !proxy.Valid() || !SafeProxyUrl(origin, origin))
      throw std::invalid_argument("Invalid relay settings");
    // Ensure libcurl's platform setup (including Winsock) has run before the listener starts.
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> init(curl_easy_init(), curl_easy_cleanup);
    if (!init)
      throw std::runtime_error("Unable to initialize the playback transport");
    // Bind the previous loopback port before publishing any saved route. A busy port or invalid
    // cache must not stop playback or expose a playback route from a prior instance.
    if (!RestoreArtwork(artwork.previous) || !Listen(port))
    {
      logos.clear();
      routes.clear();
      unclaimed.clear();
      if (!Listen(0))
        throw std::runtime_error("Unable to bind the playback relay to loopback");
    }
    try
    {
      host = "127.0.0.1:" + std::to_string(port);
      worker = std::thread([this] { Run(); });
    }
    catch (...)
    {
      CloseSocket(listener);
      throw;
    }
  }

  bool Listen(unsigned short requested)
  {
    const auto fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == CURL_SOCKET_BAD)
      return false;
    // Permit an immediate restart after a completed GET leaves an accepted socket in TIME_WAIT.
    // Windows SO_REUSEADDR would allow a second listener on the same address.
    const int one = 1;
#ifdef _WIN32
    const int option = SO_EXCLUSIVEADDRUSE;
#else
    const int option = SO_REUSEADDR;
#endif
    sockaddr_in address{};
    address.sin_port = htons(requested);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (!Nonblocking(fd) || setsockopt(fd, SOL_SOCKET, option, reinterpret_cast<const char*>(&one), sizeof(one)) != 0 ||
        bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0 || listen(fd, 16) != 0)
    {
      CloseSocket(fd);
      return false;
    }
    listener = fd;
    port = ntohs(address.sin_port);
    return true;
  }

  static bool ParseArtwork(const std::string& origin, const std::string& saved, unsigned short& savedPort,
                           std::map<std::string, std::string>& entries)
  {
    // The origin is a comparison only. Rebuild every upstream URL from the configured server
    // and a numeric ID. No URL, query string, header, stream or catch-up session is replayed.
    if (saved.empty() || saved.back() != '\n')
      return false;
    std::istringstream input(saved);
    std::string line;
    if (!std::getline(input, line) || line != "artwork-v1 " + ToLower(origin) || !std::getline(input, line) ||
        line.empty() || line.size() > 5 || line.find_first_not_of("0123456789") != std::string::npos)
      return false;
    const auto previousPort = std::stoi(line);
    if (previousPort < 1024 || previousPort > 65535)
      return false;
    savedPort = static_cast<unsigned short>(previousPort);
    std::set<std::string> ids;
    while (std::getline(input, line))
    {
      if (line == "end")
        return !entries.empty() && input.peek() == std::char_traits<char>::eof();
      if (entries.size() >= kMaxLogos || line.size() < 34 || line.size() > 53 || line[32] != ' ')
        return false;
      const auto id = line.substr(0, 32);
      const auto number = line.substr(33);
      if (id.find_first_not_of("0123456789abcdef") != std::string::npos ||
          number.find_first_not_of("0123456789") != std::string::npos)
        return false;
      if (!entries.emplace(number, id).second || !ids.insert(id).second)
        return false;
    }
    return false;
  }

  bool RestoreArtwork(const std::string& saved)
  {
    if (!ParseArtwork(origin, saved, port, logos))
      return false;
    for (const auto& [number, id] : logos)
    {
      routes.emplace(id, Route{origin + kLogos + number + "/cache/", routeNow(), true});
      unclaimed.insert(number);
    }
    return true;
  }

  // Batch writes on the worker and flush on a normal shutdown. No disk access in Kodi's EPG callbacks.
  void SaveArtwork() noexcept
  try
  {
    if (!saveArtwork || !artworkDirty.exchange(false))
      return;
    std::string data;
    {
      std::lock_guard<std::mutex> lock(mutex);
      data = "artwork-v1 " + ToLower(origin) + '\n' + std::to_string(port) + '\n';
      for (const auto& [number, id] : logos)
        data += id + ' ' + number + '\n';
      data += "end\n";
    }
    if (!saveArtwork(data))
      artworkDirty = true;
  }
  catch (...)
  {
    // Persistence is optional. A failed write must not take down the listener or throw from Stop.
    artworkDirty = true;
  }

  void Stop()
  {
    stop = true;
    if (worker.joinable())
    {
      worker.join();
      CloseSocket(listener);
      listener = CURL_SOCKET_BAD;
      SaveArtwork();
    }
  }
  ~Server()
  {
    Stop();
  }

  bool Expired(const std::string& id, const Route& route, Clock::time_point now) const
  {
    return !route.logo && !route.active && id != currentCatchup && route.lastUsed < now - 5min;
  }

  void Expire()
  {
    const auto now = routeNow();
    for (auto it = routes.begin(); it != routes.end();)
    {
      if (Expired(it->first, it->second, now))
        it = routes.erase(it);
      else
        ++it;
    }
  }

  std::string Register(const std::string& url, int channelId = 0)
  {
    if (stop)
      return {};
    if (channelId)
    {
      if (!proxy.standardLogin || !resolveLive || channelId < 0 || !url.empty())
        return {};
    }
    else if (!relay::AllowedMedia(url, origin))
      return {};
    std::lock_guard<std::mutex> lock(mutex);
    if (stop)
      return {};
    const auto prefix = "http://" + host + "/";
    const auto path = url.find('/', 8);
    const bool logo = !channelId && url.find(kLogos, 8) == path;
    const bool catchup = !channelId && url.find(kCatchup, 8) == path;
    if (proxy.standardLogin && !channelId && !logo && !catchup)
      return {}; // Never accept the native, network-only live URL in this mode.
    std::string number;
    if (logo)
    {
      const auto start = path + std::char_traits<char>::length(kLogos);
      number = url.substr(start, url.find('/', start) - start);
      if (number.size() > 20)
        return {};
      const auto it = logos.find(number);
      if (it != logos.end())
      {
        unclaimed.erase(number);
        // Use the current feed's URL, including any fresh cache query, only while this instance lives.
        routes.at(it->second).url = url;
        return prefix + it->second;
      }
      if (logos.size() >= kMaxLogos)
      {
        auto unused = std::find_if(unclaimed.begin(), unclaimed.end(),
                                   [&](const auto& key) { return !routes.at(logos.at(key)).active; });
        if (unused == unclaimed.end())
          return {};
        routes.erase(logos.at(*unused));
        logos.erase(*unused);
        unclaimed.erase(unused);
      }
    }
    else
    {
      // Kodi may request the same programme twice on start. Both lookups must
      // return the same retained URL, regardless of which one the player uses.
      if (catchup && !currentCatchup.empty() && routes.at(currentCatchup).url == url)
        return prefix + currentCatchup;
      if (!catchup)
      {
        // Repeated Kodi probes of one live URL share a slot, even at capacity.
        const auto now = routeNow();
        for (auto& [id, route] : routes)
        {
          if (!route.logo && route.channelId == channelId && route.url == url && !Expired(id, route, now))
          {
            route.lastUsed = now;
            currentCatchup.clear();
            return prefix + id;
          }
        }
      }
      Expire();
      if (routes.size() - logos.size() >= 256)
        return {};
    }
    const std::string id = NewId();
    if (!routes.emplace(id, Route{url, routeNow(), logo, channelId}).second)
      return {};
    if (logo)
    {
      logos.emplace(number, id);
      artworkDirty = true;
    }
    else
      currentCatchup = catchup ? id : std::string{};
    return prefix + id;
  }

  void Run() noexcept
  try
  {
    std::vector<std::future<void>> jobs;
    jobs.reserve(12);
    auto nextExpiry = Clock::now() + 30s;
    while (!stop)
    {
      if (Clock::now() >= nextExpiry)
      {
        SaveArtwork();
        std::lock_guard<std::mutex> lock(mutex);
        Expire();
        nextExpiry = Clock::now() + 30s;
      }
      const int ready = WaitForSocketReady(listener, false, 200ms);
      if (ready < 0)
      {
        // The wait retries interruptions. A permanent failure must stop registrations
        // before this worker joins the outstanding connections.
        stop = true;
        break;
      }
      if (ready == 0)
        continue;
      sockaddr_in peer{};
#ifdef _WIN32
      int length = sizeof(peer);
#else
      socklen_t length = sizeof(peer);
#endif
      const auto client = accept(listener, reinterpret_cast<sockaddr*>(&peer), &length);
      if (client == CURL_SOCKET_BAD)
      {
        // A queued connection keeps the listener readable even when accept runs out of descriptors.
        std::this_thread::sleep_for(50ms);
        continue;
      }
      jobs.erase(std::remove_if(jobs.begin(), jobs.end(),
                                [](auto& j) { return j.wait_for(0ms) == std::future_status::ready; }),
                 jobs.end());
      if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK) || jobs.size() >= 12 || !Nonblocking(client))
      {
        CloseSocket(client);
        continue;
      }
      try
      {
        jobs.emplace_back(std::async(std::launch::async,
                                     [this, client]
                                     {
                                       try
                                       {
                                         Serve(client);
                                       }
                                       catch (...)
                                       { /* close on allocation or transport failure */
                                       }
                                       CloseSocket(client);
                                     }));
      }
      catch (...)
      {
        CloseSocket(client);
      }
    }
    // Futures join before the listener thread exits and before state is destroyed.
  }
  catch (...)
  {
    stop = true;
  }

  void Serve(Socket client)
  {
    const auto deadline = Clock::now() + 5s;
    std::string message;
    while (!stop && Clock::now() < deadline && message.size() < 16384)
    {
      const int ready = WaitForSocketReady(client, false, 200ms);
      if (ready < 0)
        return;
      if (!ready)
        continue;
      char data[2048];
      const auto n = recv(client, data, sizeof(data), 0);
      if (n <= 0)
        return;
      message.append(data, n);
      if (message.find("\r\n\r\n") != std::string::npos)
        break;
    }
    relay::Request request;
    std::string url;
    bool logo = false;
    int channelId = 0;
    if (relay::ParseRequest(message, host, request))
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = routes.find(request.id);
      if (it != routes.end())
      {
        auto& route = it->second;
        if (!Expired(it->first, route, routeNow()))
        {
          url = route.url;
          logo = route.logo;
          channelId = route.channelId;
          ++route.active;
        }
      }
    }
    if (url.empty() && !channelId)
    {
      constexpr char missing[] = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
      Send(client, missing, sizeof(missing) - 1, stop);
      return;
    }
    try
    {
      // Resolve outside the route lock. A profile refresh can block on network I/O.
      Stream(client, channelId ? resolveLive(channelId) : url, request, logo, channelId != 0);
    }
    catch (...)
    {
      // Release the route even if a transport allocation failed.
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto& route = routes.at(request.id);
    --route.active;
    route.lastUsed = routeNow();
  }

  void Stream(Socket client, std::string url, const relay::Request& request, bool logo, bool xtream)
  {
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        proxy.UsesHeader() ? curl_slist_append(nullptr, proxy.Header().c_str()) : nullptr, curl_slist_free_all);
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* curl = handle.get();
    if (!curl || (proxy.UsesHeader() && !headers))
      return;
    const CatchupPause pause{pausedReader, [this, &request]
                             {
                               std::lock_guard<std::mutex> lock(mutex);
                               return currentCatchup == request.id;
                             }};
    Transfer transfer{client, stop, curl, request.head, pause};
    if (curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(timeout)) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(timeout)) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOBODY, request.head ? 1L : 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &Transfer::Write) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &Transfer::Header) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &Transfer::Progress) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L) != CURLE_OK ||
        (!request.range.empty() && curl_easy_setopt(curl, CURLOPT_RANGE, request.range.c_str()) != CURLE_OK))
      return;
    for (int hop = 0; hop <= 5 && !stop; ++hop)
    {
      if (!SafeProxyUrl(url, origin) || curl_easy_setopt(curl, CURLOPT_URL, url.c_str()) != CURLE_OK)
        break;
      transfer.responseFields.clear();
      auto res = curl_easy_perform(curl);
      if (transfer.started || stop)
      {
        // Without a length, a normal close tells the player the entire stream arrived.
        // Reset only an interrupted close-delimited response. The worker owns the close.
        if (transfer.closeDelimited && res != CURLE_OK && !stop)
        {
          const linger reset{1, 0};
          setsockopt(client, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset));
        }
        return;
      }
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
      {
        char* location = nullptr;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
        if (xtream || !location || !SafeProxyUrl(location, origin))
        {
          if (!logo && !request.head && onRedirect)
            onRedirect();
          break;
        }
        url = location;
        continue;
      }
      if ((res == CURLE_OK && (code == 200 || code == 206)) || code == 416 || code == 403 || code == 401 ||
          code == 404 || code == 503)
      {
        transfer.Reply(code);
        return;
      }
      break;
    }
    transfer.Reply(502);
  }
};

bool PlaybackRelay::ValidArtworkSnapshot(const std::string& origin, const std::string& saved)
{
  unsigned short port = 0;
  std::map<std::string, std::string> entries;
  return Server::ParseArtwork(origin, saved, port, entries);
}

PlaybackRelay::PlaybackRelay(std::string origin, ProxyAuth proxy, int timeoutSeconds, std::function<void()> onRedirect,
                             RouteClock routeClock, ArtworkStore artwork, LiveResolver liveResolver)
    : m_server(std::make_unique<Server>(std::move(origin), std::move(proxy), timeoutSeconds, std::move(onRedirect),
                                        routeClock, std::move(artwork), std::move(liveResolver)))
{
}
PlaybackRelay::~PlaybackRelay() = default;
void PlaybackRelay::Stop()
{
  m_server->Stop();
}
std::string PlaybackRelay::ArtworkForKodi(const std::string& url)
{
  // Metadata can contain external images or even playback URLs. Never register those as artwork.
  const auto path = url.find_first_of("/?", 8);
  if (path == std::string::npos || url.find(kLogos, path) != path || !IsSameOrigin(url, m_server->origin))
    return url;
  return Register(url); // Also checks the numeric logo ID and exact cache path.
}
std::string PlaybackRelay::RegisterXtream(int channelId)
{
  return channelId > 0 ? m_server->Register({}, channelId) : std::string{};
}
std::string PlaybackRelay::Register(const std::string& url)
{
  return m_server->Register(url);
}
} // namespace dispatcharr
