// This executable alone links with --wrap=curl_easy_init to trust a throwaway
// loopback certificate. No changes to runner trust or production verification.
#include "DispatcharrClient.h"
#include "PlaybackRelay.h"
#include "WebSocketClient.h"
#include "kodi_stub.h"

#include <curl/curl.h>
#include <cassert>
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <thread>

using namespace dispatcharr;
extern "C" CURL* __real_curl_easy_init();
extern "C" CURL* __wrap_curl_easy_init()
{
  CURL* curl = __real_curl_easy_init();
  if (curl)
    curl_easy_setopt(curl, CURLOPT_CAINFO, std::getenv("PROXY_TEST_CERT"));
  return curl;
}

// Only this driver wraps poll. Arm a fault while the listener is the sole waiter.
static std::atomic<int> nextWaitError{0};
extern "C" int __real_poll(pollfd*, nfds_t, int);
extern "C" int __wrap_poll(pollfd* fds, nfds_t n, int timeout)
{
  if (n == 1 && timeout == 200 && fds[0].events == POLLIN)
  {
    if (const int fault = nextWaitError.exchange(0))
    {
      errno = fault;
      return -1;
    }
  }
  return __real_poll(fds, n, timeout);
}

// Leave the first connection queued twice. Only the relay's listener thread calls accept.
static int acceptAttempts = 0;
extern "C" int __real_accept(int, sockaddr*, socklen_t*);
extern "C" int __wrap_accept(int fd, sockaddr* address, socklen_t* length)
{
  static auto lastFailure = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (acceptAttempts == 1 || acceptAttempts == 2)
    assert(now - lastFailure >= std::chrono::milliseconds(40));
  if (++acceptAttempts <= 2)
  {
    lastFailure = now;
    errno = EMFILE;
    return -1;
  }
  return __real_accept(fd, address, length);
}

static std::atomic<int> pausedMinutes{0};
static std::chrono::steady_clock::time_point RouteTime()
{
  return std::chrono::steady_clock::now() + std::chrono::minutes(pausedMinutes.load());
}

static void CheckLiveRegistrations(const std::string& base, const ProxyAuth& proxy, const std::string& playback)
{
  std::string saved;
  PlaybackRelay relay(base, proxy, 5, {}, RouteTime,
                      {{},
                       [&](const std::string& data)
                       {
                         saved = data;
                         return true;
                       }});
  const auto url = base + "/proxy/ts/stream/one?output_format=mpegts";
  const auto first = relay.Register(url);
  assert(!first.empty());
  const auto artwork = base + "/api/channels/logos/7/cache/";
  const auto logo = relay.ArtworkForKodi(artwork);
  assert(!logo.empty() && logo != first && logo == relay.Register(artwork));
  const std::string external = "https://images.example/api/channels/logos/7/cache/";
  assert(relay.ArtworkForKodi(external) == external);
  assert(relay.ArtworkForKodi(url) == url);
  assert(relay.ArtworkForKodi(playback) == playback);
  assert(relay.ArtworkForKodi(base + "/api/channels/logos/bad/cache/").empty());
  assert(relay.Register(base + "?url=/api/channels/logos/7/cache/").empty());
  for (int i = 0; i < 300; ++i)
    assert(relay.Register(url) == first);
  assert(!relay.Register(playback).empty());
  pausedMinutes += 4;
  assert(relay.Register(url) == first);
  pausedMinutes += 2;
  // The repeated lookup refreshed the live route and released the old catch-up route.
  assert(relay.Register(url) == first);
  for (int i = 1; i < 256; ++i)
  {
    const auto other = relay.Register(url + "&variant=" + std::to_string(i));
    assert(!other.empty() && other != first);
  }
  assert(relay.Register(url + "&variant=256").empty());
  assert(relay.Register(url) == first);
  pausedMinutes += 6;
  const auto replacement = relay.Register(url);
  assert(!replacement.empty() && replacement != first);
  // Artwork keeps its identity for the session, even after live routes expire.
  assert(relay.Register(artwork) == logo);
  assert(!relay.Register(playback).empty());
  relay.Stop();
  assert(relay.ArtworkForKodi(artwork).empty());
  assert(!saved.empty() && saved.find(proxy.value) == std::string::npos &&
         saved.find("session_id") == std::string::npos);
  PlaybackRelay restarted(base, proxy, 5, {}, RouteTime, {saved, {}});
  assert(restarted.ArtworkForKodi(artwork) == logo);
  assert(restarted.ArtworkForKodi(external) == external);
  // If the previous port is in use, a second instance still has its own working relay.
  PlaybackRelay busy(base, proxy, 5, {}, RouteTime, {saved, {}});
  const auto alternate = busy.ArtworkForKodi(artwork);
  assert(!alternate.empty() && alternate != logo && !busy.Register(url).empty());
  restarted.Stop();
  const auto checkRejected = [&](std::string data)
  {
    PlaybackRelay fresh(base, proxy, 5, {}, RouteTime, {std::move(data), {}});
    const auto path = fresh.ArtworkForKodi(artwork);
    assert(!path.empty() && path.substr(path.rfind('/')) != logo.substr(logo.rfind('/')));
  };
  checkRejected(saved.substr(0, saved.size() - 4)); // missing end marker
  checkRejected(saved + "extra\n");
  auto wrongOrigin = saved;
  wrongOrigin.replace(wrongOrigin.find(base), base.size(), "https://other.invalid:443");
  checkRejected(wrongOrigin);
  auto injected = saved;
  injected.replace(injected.find(" 7\n"), 3, " ../api/\n");
  checkRejected(injected);
}

int main(int argc, char** argv)
{
  assert(argc == 3 || argc == 4);
  curl_global_init(CURL_GLOBAL_DEFAULT);
  InitKodiStub();
  Config config;
  config.host = "127.0.0.1";
  config.port = std::stoi(argv[1]);
  config.useHttps = config.verifySsl = true;
  config.timeoutSeconds = 5;
  config.username = "test";
  config.password = "test";
  config.apiKey = "test-dvr";
  if (argc == 4 && std::string(argv[3]) == "standard")
  {
    config.proxy.standardLogin = true;
    for (int fault : {0, 1, 2})
    {
      auto bad = config;
      if (fault == 0)
        bad.verifySsl = false;
      if (fault == 1)
        bad.useHttps = false;
      if (fault == 2)
        bad.proxy = {"X-Old", "stale", true};
      try
      {
        DispatcharrClient rejected(bad);
        assert(false);
      }
      catch (const std::invalid_argument&)
      {
      }
    }
    {
      std::string error, guide, version;
      auto missing = config;
      missing.username = "no-xc";
      DispatcharrClient noXc(missing);
      assert(!noXc.GetXmlTvGuide(guide, error) && error.find("Xtream password") != std::string::npos);
      assert(noXc.XtreamLiveUrl(10).empty());
      DispatcharrClient client(config);
      assert(client.GetServerVersion(version, error) && version == "test");
      assert(client.EnsureAuthenticated(error));
      std::vector<Channel> channels;
      assert(client.GetChannels(channels, error) && channels.size() == 1);
      assert(client.GetXmlTvGuide(guide, error) && guide == "<tv/>");
      const auto base = client.ProxyOrigin();
      std::string saved;
      PlaybackRelay relay(base, config.proxy, 5, {}, RouteTime,
                          {{},
                           [&](const std::string& data)
                           {
                             saved = data;
                             return true;
                           }},
                          [&](int id) { return client.XtreamLiveUrl(id); });
      assert(relay.Register(base + "/proxy/ts/stream/test").empty());
      assert(relay.RegisterXtream(0).empty());
      // Piers must also warm the authenticated route. The native URL is deliberately blocked.
      assert(client.StartLiveStreamWarmUp(base + "/proxy/ts/stream/test", 10));
      const auto live = relay.RegisterXtream(10);
      assert(!live.empty() && live == relay.RegisterXtream(10) && live != relay.RegisterXtream(11));
      assert(live.find("xc-secret") == std::string::npos);
      std::string playback;
      assert(client.CreateCatchupSession("face", 1700000000, 60, playback, error));
      WebSocketClient ws;
      assert(ws.Connect(config.host, config.port, true, "/ws/?token=jwt", true, 5, error, config.proxy));
      ws.Close();
      uint8_t bytes[4]{};
      int64_t id = 0;
      assert(client.OpenRecordingStream(1, id, error));
      assert(client.SeekRecordedStream(id, 2, SEEK_SET) == 2);
      assert(client.ReadRecordedStream(id, bytes, 4) == 4);
      client.CloseRecordedStream(id);
      assert(std::string(reinterpret_cast<char*>(bytes), 4) == "2345");
      assert(client.OpenLiveTimeshiftStream("abcd", error));
      // Refresh the growing fixture past the three-segment read-ahead margin before seeking.
      assert(client.SeekLiveTimeshiftStream(0, SEEK_END) == 30);
      assert(client.SeekLiveTimeshiftStream(22, SEEK_SET) == 22);
      assert(client.ReadLiveTimeshiftStream(bytes, 4) == 4);
      assert(std::string(reinterpret_cast<char*>(bytes), 4) == "2345");
      client.CloseLiveTimeshiftStream();
      std::cout << live << std::endl
                << relay.RegisterXtream(11) << std::endl
                << relay.Register(playback) << std::endl
                << relay.ArtworkForKodi(client.GetChannelLogoUrl(7)) << std::endl;
      std::string done;
      std::getline(std::cin, done);
      assert(done == "stop");
      relay.Stop();
      assert(!saved.empty() && saved.find("xc-secret") == std::string::npos);
    }
    curl_global_cleanup();
    return 0;
  }
  config.proxy = {"X-Dispatcharr-Proxy", "proxy-test-canary"};
  g_logWatch = config.proxy.value;
  if (argc == 4)
  {
    // A second process, before Kodi requests any updated listings. No registration of the old EPG tag.
    std::ifstream file(argv[2], std::ios::binary);
    std::string saved{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    assert(!saved.empty());
    const auto base = "https://127.0.0.1:" + std::to_string(config.port);
    {
      PlaybackRelay restored(base, config.proxy, 5, {}, RouteTime, {saved, {}});
      std::cout << "restored" << std::endl;
      std::string command;
      std::getline(std::cin, command);
      assert(command == "refresh");
      std::cout << restored.ArtworkForKodi(base + "/api/channels/logos/8/cache/") << std::endl;
    }
    curl_global_cleanup();
    return 0;
  }
  std::string error, guide, version;
  std::atomic<int> refused{0};
  {
    DispatcharrClient client(config);
    assert(client.GetServerVersion(version, error) && version == "test");
    assert(client.EnsureAuthenticated(error));
    std::vector<Channel> channels;
    assert(client.GetChannels(channels, error) && channels.size() == 1);
    assert(client.GetXmlTvGuide(guide, error) && guide == "<tv/>");
    assert(!client.GetXmlTvGuide(guide, error, nullptr, 2));
    for (const auto* channel : {"escaped-error", "escaped-message"})
    {
      bool retryable = false;
      assert(!client.StartTimeshiftBuffer(channel, error, &retryable));
      assert(retryable && !error.empty() && error.find(config.proxy.value) == std::string::npos);
    }
    // Require the fallback diagnostics, so an unrelated transport failure cannot pass these checks.
    assert(!client.StopTimeshiftBuffer("escaped-stop", "", "", error));
    assert(error == "timeshift_buffer plugin returned an error");
    std::vector<RecordingEdlEntry> edl;
    assert(!client.GetRecordingEdl(1, edl, error));
    assert(error == "recording_edl plugin returned an error" && edl.empty());
    uint8_t liveBytes[4]{};
    for (const auto* channel : {"test", "fallback"})
    {
      assert(client.OpenLiveTimeshiftStream(channel, error));
      if (std::string(channel) == "test")
      {
        // Pausing stops segment reads. Kodi still polls length, keeping the viewer registered.
        std::this_thread::sleep_for(std::chrono::milliseconds(10100));
        assert(client.GetLiveTimeshiftStreamLength() == 60);
      }
      // After the manifest grows from three to six segments the live edge has a three-segment
      // read-ahead margin. SEEK_END forces a fresh poll even inside the throttle interval.
      assert(client.SeekLiveTimeshiftStream(0, SEEK_END) == 30);
      assert(client.SeekLiveTimeshiftStream(22, SEEK_SET) == 22);
      assert(client.ReadLiveTimeshiftStream(liveBytes, 4) == 4);
      assert(std::string(reinterpret_cast<char*>(liveBytes), 4) == "2345");
      assert(client.SeekLiveTimeshiftStream(4, SEEK_SET) == 4);
      assert(client.ReadLiveTimeshiftStream(liveBytes, 4) == 4);
      assert(std::string(reinterpret_cast<char*>(liveBytes), 4) == "4567");
      client.CloseLiveTimeshiftStream();
    }
    assert(client.OpenLiveTimeshiftStream("gone", error));
    const auto beforeLoss = g_notifyCount.load();
    assert(client.ReadLiveTimeshiftStream(liveBytes, 4) == 0);
    assert(client.ReadLiveTimeshiftStream(liveBytes, 4) == 0);
    assert(g_notifyCount == beforeLoss + 1);
    {
      std::lock_guard<std::mutex> lock(g_notifyMutex);
      assert(g_lastNotify.find("Play the channel again") != std::string::npos);
    }
    client.CloseLiveTimeshiftStream();
    for (const auto* channel : {"redirect", "denied"})
    {
      assert(!client.OpenLiveTimeshiftStream(channel, error));
      assert(error.find("/timeshift/") != std::string::npos && !client.IsLiveTimeshiftStreamOpen());
    }
    assert(!client.OpenLiveTimeshiftStream("escape", error));
    assert(client.OpenLiveTimeshiftStream("unsafe", error));
    assert(client.ReadLiveTimeshiftStream(liveBytes, 4) == 0);
    client.CloseLiveTimeshiftStream();
    std::string playback;
    assert(client.CreateCatchupSession("test", 1700000000, 60, playback, error));
    WebSocketClient ws;
    assert(ws.Connect(config.host, config.port, true, "/ws/?token=jwt", true, 5, error, config.proxy));
    ws.Close();
    assert(!ws.Connect(config.host, config.port, true, "/ws/refused", true, 5, error, config.proxy));
    assert(error.find(config.proxy.value) == std::string::npos);
    uint8_t bytes[4]{};
    int64_t id = 0;
    assert(client.OpenRecordingStream(1, id, error));
    assert(client.SeekRecordedStream(id, 2, SEEK_SET) == 2);
    assert(client.ReadRecordedStream(id, bytes, 4) == 4);
    client.CloseRecordedStream(id);
    assert(std::string(reinterpret_cast<char*>(bytes), 4) == "2345");
    nextWaitError = EINTR;
    PlaybackRelay::ArtworkStore store;
    store.save = [&](const std::string& data)
    {
      std::ofstream out(argv[2], std::ios::binary);
      out << data;
      out.close();
      return out.good();
    };
    PlaybackRelay relay(client.ProxyOrigin(), config.proxy, 5, [&] { ++refused; }, RouteTime, std::move(store));
    const std::string base = client.ProxyOrigin();
    for (const auto& url :
         {base + "/proxy/ts/stream/test?output_format=mpegts", base + "/proxy/ts/stream/redirect",
          base + "/proxy/ts/stream/hop", base + "/proxy/ts/stream/recover", playback, client.GetChannelLogoUrl(7)})
    {
      auto local = relay.Register(url);
      assert(local.find("http://127.0.0.1:") == 0 && local.find(config.proxy.value) == std::string::npos);
      if (url == playback)
        assert(relay.Register(playback) == local);
      if (url == client.GetChannelLogoUrl(7))
        assert(relay.ArtworkForKodi(base + "/api/channels/logos/7/cache/") == local);
      std::cout << local << std::endl;
    }
    std::cout << relay.ArtworkForKodi(base + "/api/channels/logos/8/cache/?v=logo-query-canary") << std::endl;
    std::string done;
    std::getline(std::cin, done);
    assert(done == "pause" && nextWaitError == 0);
    pausedMinutes = 6;
    std::cout << "paused" << std::endl;
    std::getline(std::cin, done);
    assert(done == "switch");
    // The new live stream releases the retained catch-up URL. Exercise both
    // registration-time cleanup and the per-request expiration check.
    assert(!relay.Register(base + "/proxy/ts/stream/other").empty());
    pausedMinutes = 12;
    std::cout << "switched" << std::endl;
    std::getline(std::cin, done);
    assert(done == "stop");
    relay.Stop();
    assert(acceptAttempts >= 3);
    assert(refused == 1);

    CheckLiveRegistrations(base, config.proxy, playback);
    nextWaitError = EIO;
    PlaybackRelay failed(base, config.proxy, 5, {});
    for (int i = 0; i < 200 && nextWaitError != 0; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(nextWaitError == 0);
    for (int i = 0; i < 100 && !failed.Register(playback).empty(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(failed.Register(playback).empty());
  }
  {
    auto xcConfig = config;
    xcConfig.username = "xc";
    DispatcharrClient xc(xcConfig);
    long status = 0;
    std::map<std::string, int> ids;
    assert(xc.GetXmlTvGuide(guide, error, &status, 3, nullptr, &ids));
    assert(status == 200 && guide == "<tv/>" && ids.at("6") == 10);
    assert(xc.GetXmlTvGuide(guide, error, &status) && status == 200);
    for (int days : {1, 2, 4, 5})
    {
      assert(!xc.GetXmlTvGuide(guide, error, &status, days));
      assert(status == (days == 1 ? 401 : days == 2 ? 403 : 302));
      assert(guide.empty() && error.find("xc-secret") == std::string::npos);
    }
    xcConfig.username = "broken";
    DispatcharrClient broken(xcConfig);
    assert(!broken.GetXmlTvGuide(guide, error));
    assert(error.find("xc-secret") == std::string::npos);
  }
  config.proxy.value = "rejected-test-value";
  {
    DispatcharrClient denied(config);
    assert(!denied.GetServerVersion(version, error));
    assert(error.find(config.proxy.value) == std::string::npos);
  }
  assert(g_logWatchCount == 0);
  curl_global_cleanup();
}
