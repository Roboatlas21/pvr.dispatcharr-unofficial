#include "PlaybackRelay.h"
#include "PluginUrlUtil.h"
#include "WebSocketHandshake.h"

#include <catch2/catch_test_macros.hpp>

using namespace dispatcharr;

TEST_CASE("Proxy credentials are optional and cannot inject or replace authentication and routing headers", "[proxy]")
{
  ProxyAuth empty;
  CHECK_FALSE(empty.Enabled());
  CHECK(empty.Valid());
  CHECK(empty.Header().empty());
  ProxyAuth auth{"X-Dispatcharr-Proxy", "test-value"};
  REQUIRE(auth.Valid());
  CHECK(auth.Header() == "X-Dispatcharr-Proxy: test-value");
  CHECK(BuildWebSocketHandshakeRequest("/ws/", "media.example", 443, "key", auth.Header())
            .find("\r\nX-Dispatcharr-Proxy: test-value\r\n\r\n") != std::string::npos);
  for (auto name :
       {"", "Authorization", "Host", "X-API-key", "X-FORWARDED-For", "X-Real-IP", "X-Name: bad", "X-a\r\nTest"})
    CHECK_FALSE((ProxyAuth{name, "test"}.Valid()));
  for (auto value : {"", "has space", "x\r\nHeader", "x\t", "abc\n"})
    CHECK_FALSE((ProxyAuth{"X-Proxy", value}.Valid()));
}

TEST_CASE("Media routes bind to a verified origin and known Dispatcharr paths", "[proxy]")
{
  const std::string origin = "https://media.example:443";
  CHECK(relay::AllowedMedia("https://MEDIA.example/proxy/ts/stream/ch-7?output_format=mpegts", origin));
  CHECK(relay::AllowedMedia(origin + "/proxy/catchup/ch-7?session_id=opaque", origin));
  CHECK(relay::AllowedMedia(origin + "/api/channels/logos/23/cache/", origin));
  for (auto prefix : {"http://media.example", "https://provider.example", "https://media.example:9191",
                      "https://user@media.example", "https://media.example@provider.example", "https://media.example:"})
    CHECK_FALSE(SafeProxyUrl(std::string(prefix) + "/proxy/ts/stream/x", origin));
  for (auto path : {"/api/accounts/", "/proxy/ts/stream/../secret", "/proxy/catchup/abc|x=y", "/proxy/ts/stream/a%2fb",
                    "/proxy/catchup/", "/api/channels/logos/xyz/cache/"})
    CHECK_FALSE(relay::AllowedMedia(origin + path, origin));
}

TEST_CASE("Timeshift binds the plugin token to the selected channel on the configured HTTPS mount", "[proxy]")
{
  const std::string origin = "https://[::1]:8443";
  CHECK(BuildProxiedTimeshiftBaseUrl(origin, "a-7", "A_b-z0", "/a-7/") == origin + "/timeshift/a-7/");
  for (const auto* bad : {"http://media:9192", "https://user@media", "https://media/other", "https://media?q=x"})
    CHECK(BuildProxiedTimeshiftBaseUrl(bad, "a", "token", "/a/").empty());
  for (const auto* bad : {"", "../", "/x", "a/b", "a%2fb", "a?b", "a#b", "a\\b", "a&x=y", "a\r\n"})
  {
    CHECK(BuildProxiedTimeshiftBaseUrl(origin, bad, "token", "/" + std::string(bad) + "/").empty());
    CHECK(BuildProxiedTimeshiftBaseUrl(origin, "a", bad, "/a/").empty());
  }
  for (const auto* bad : {"/other/", "/a/../", "/a/%2e%2e/", "//evil/", "/a/?", "/a"})
    CHECK(BuildProxiedTimeshiftBaseUrl(origin, "a", "token", bad).empty());
}

TEST_CASE("Connection options suppress Range in either order without weakening request validation", "[proxy]")
{
  const std::string host = "127.0.0.1:45678";
  const std::string base = "GET /" + std::string(32, 'a') + " HTTP/1.1\r\nHost: " + host + "\r\n";
  const std::string range = "Range: bytes=3-6\r\n";
  const std::string local = "Connection: keep-alive\r\ncOnNeCtIoN: foo,\t RaNgE ,bar\r\n";
  relay::Request req;
  for (const auto& fields : {range + local, local + range})
  {
    REQUIRE(relay::ParseRequest(base + fields + "\r\n", host, req));
    CHECK(req.range.empty());
  }
  REQUIRE(relay::ParseRequest(base + "Connection: Accept-Ranges, X-Range\r\n" + range + "\r\n", host, req));
  CHECK(req.range == "3-6");
  CHECK_FALSE(relay::ParseRequest(base + range + local + range + "\r\n", host, req));
  CHECK_FALSE(relay::ParseRequest(base + range + "Connection : Range\r\n\r\n", host, req));
  CHECK_FALSE(relay::ParseRequest(base + "Connection: Host\r\nHost: other.example\r\n\r\n", host, req));
  CHECK_FALSE(
      relay::ParseRequest(base + "Connection: Transfer-Encoding\r\nTransfer-Encoding: chunked\r\n\r\n", host, req));
}

TEST_CASE("Loopback relay accepts only a registered id shape, exact Host and one range", "[proxy]")
{
  const std::string host = "127.0.0.1:45678";
  const std::string id(32, 'a');
  const std::string base = "/" + id + " HTTP/1.1\r\nHost: " + host + "\r\n";
  relay::Request req;
  REQUIRE(relay::ParseRequest("GET " + base + "Range: bytes=5-19\r\n\r\n", host, req));
  CHECK(req.id == id);
  CHECK(req.range == "5-19");
  CHECK_FALSE(req.head);
  REQUIRE(relay::ParseRequest("HEAD " + base + "\r\n", host, req));
  CHECK(req.head);
  CHECK_FALSE(relay::ParseRequest("POST " + base + "\r\n", host, req));
  CHECK_FALSE(relay::ParseRequest("GET " + base + "\r\n", "other.example", req));
  CHECK_FALSE(relay::ParseRequest("GET https://other.example" + base + "\r\n", host, req));
  for (auto line : {"Range: bytes=-", "Range: bytes=4-2,5-6", "Range: bytes=abcd", "Transfer-Encoding: chunked",
                    "Host: other.example", "Origin: https://other.example", "Range: bytes=0-\r\nRange: bytes=2-"})
    CHECK_FALSE(relay::ParseRequest("GET " + base + line + "\r\n\r\n", host, req));
}
