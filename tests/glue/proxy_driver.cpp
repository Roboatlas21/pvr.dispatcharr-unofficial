// This executable alone links with --wrap=curl_easy_init to trust a throwaway
// loopback certificate. No changes to runner trust or production verification.
#include "DispatcharrClient.h"
#include "PlaybackRelay.h"
#include "WebSocketClient.h"
#include "kodi_stub.h"

#include <curl/curl.h>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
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

int main(int argc, char** argv)
{
  assert(argc == 2);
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
  config.proxy = {"X-Dispatcharr-Proxy", "proxy-test-canary"};
  g_logWatch = config.proxy.value;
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
    PlaybackRelay relay(client.ProxyOrigin(), config.proxy, 5, [&] { ++refused; });
    const std::string base = client.ProxyOrigin();
    for (const auto& url :
         {base + "/proxy/ts/stream/test?output_format=mpegts", playback, base + "/proxy/ts/stream/redirect",
          client.GetChannelLogoUrl(7), base + "/proxy/ts/stream/hop"})
    {
      auto local = relay.Register(url);
      assert(local.find("http://127.0.0.1:") == 0 && local.find(config.proxy.value) == std::string::npos);
      std::cout << local << std::endl;
    }
    std::string done;
    std::getline(std::cin, done);
    assert(done == "stop");
    relay.Stop();
    assert(refused == 1);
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
