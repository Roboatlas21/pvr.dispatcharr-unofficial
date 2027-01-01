# Server-side timeshift over HTTPS

Use the fork's [reverse proxy settings](../README.md#fork-builds-with-reverse-proxy-authentication)
and the [Timeshift Buffer plugin](../dispatcharr-plugin/timeshift_buffer/README.md).
The plugin requires a Dispatcharr admin account. Use the current plugin for direct manifest
polling and conditional fetches. No plugin changes are required.

## Secure remote login

Use [the standard login configuration](STANDARD_LOGIN.md) with both optional reverse proxy fields blank. The plugin
checks the buffer token on private reads. Only the manifest, playlist and segment paths go to its
private listener. The steps below apply only when using the optional reverse proxy header.

## Route the buffer through the existing proxy

1. Keep the Dispatcharr API and plugin private. From the proxy, reach the plugin's **Buffer server port**
   (default 9192) on the all-in-one container, or the Celery worker on modular Dispatcharr 0.34+.
   A shared private container network is sufficient. The plugin uses HTTP on this internal hop.
   Use a trusted network or a protected tunnel between hosts. Never port-forward 9192 to the internet.
2. On the **same HTTPS hostname and port** used by Kodi, route `/timeshift/` to that listener.
   Require the same secret header as every other route, including on GET and HEAD. Reject missing or
   incorrect values before forwarding. Only forward the range and conditional request headers needed
   by the plugin. Keep the existing authenticated API and WebSocket routes in place.
3. Strip only the leading `/timeshift` and preserve the query string. For example,
   `/timeshift/<uuid>/manifest.json` reaches `/<uuid>/manifest.json`. The plugin requires
   its own short-lived buffer token in the query and uses the viewer ID to keep a paused viewer
   registered. Suppress query strings and credentials in access logs, error logs, tracing and
   any CDN. Disable caching and buffering. Preserve HTTP 206, Content-Range, ETag and HTTP 304.
4. In Kodi, enable HTTPS and certificate verification and configure both reverse proxy fields.
   Select **Live TV pause/rewind → Server-side (Dispatcharr plugin)**, then restart the addon.
   With secure remote login off and both proxy fields blank the client uses the original direct HTTP file server, even if
   the API uses HTTPS.

### Nginx example

Include [nginx-timeshift.conf.example](nginx-timeshift.conf.example) in the existing TLS
`server` block. Set `$dispatcharr_proxy_secret` there using a private include with the same long
random secret as Kodi. A line in that private file has the form
`set $dispatcharr_proxy_secret "<your random secret>";`. Use a random hex string and keep the file
out of source control. This example expects `X-Dispatcharr-Proxy`. Adapt the header variable
if you chose another name and replace `dispatcharr:9192` with the internal destination.
Keep the [trailing slash on proxy_pass](https://nginx.org/en/docs/http/ngx_http_proxy_module.html#proxy_pass).
Check inherited security headers if you use Nginx add_header directives. Test with `nginx -t` before reloading.

## Verify playback

- Request a path under `/timeshift/` without the proxy header, then with an incorrect value.
  Both should be denied before reaching the plugin. With only a valid header, a buffer file
  still requires its own token.
- Tune a channel, pause for at least 35 seconds, resume, rewind, seek to live, then change
  channels. Each viewer can rewind within the part of the rolling buffer they have watched.
- If the guide works but server-side playback fails, check the plugin is enabled, its storage,
  admin permissions and stream access rules. Check the route reaches the worker, strips the
  prefix, accepts HEAD and preserves query parameters. Do not share logs containing tokens.
- The addon never follows a file-server redirect. If the manifest route fails it can ask the
  authenticated Dispatcharr API for the manifest. Buffer reads still require the HTTPS mount.
  Off and Local modes do not need this route.
