# Secure remote login

This mode uses one Dispatcharr login in Kodi on Omega and Piers. It requires a verified HTTPS
endpoint and an Xtream password assigned to that account on Dispatcharr. No shared proxy secret,
device pairing, extra container or new plugin is required. Direct LAN and header-based configurations
remain available. Installing the ZIP alone leaves existing connection settings unchanged.

## Set up the server

1. Use a dedicated Dispatcharr account with a strong, unique password. Give it only the channels and DVR
   permissions needed. Set a separate random, URL-safe Xtream password on that account. Avoid slashes,
   backslashes, control characters and dot-only components in the username and Xtream password. Select
   the **Proxy** stream profile to keep media on this server. Keep other players on their own accounts.
2. Keep both origin ports private. Include [the HTTP maps](nginx-standard-http.conf.example) once inside
   nginx's `http` block. Include [the server rules](nginx-standard-server.conf.example) in a dedicated TLS
   virtual host on port 443. Replace `dispatcharr:9191` and `dispatcharr:9192` with the private Dispatcharr
   and Timeshift Buffer addresses. Remove the entire private buffer location if that plugin is absent.
   Keep the public hostname fixed, reject unknown hosts, disable HTTP access and use a trusted certificate.
   Merge with existing proxy rules carefully. Nginx Proxy Manager generates its own locations, so check
   the rendered configuration for conflicts. Keep the optional proxy header rules off this virtual host.
3. Test with `nginx -t` and stage the new rules separately. Keep the admin UI, plain guide export,
   native live stream proxy and all unrelated endpoints private. Disable logging of sensitive URLs,
   bodies and headers at every hop, including the backend, error handlers and tracing. No CDN caching.
   For real client IP limits, accept forwarding information only from explicitly trusted proxies.
4. For server-side timeshift, use the existing Timeshift Buffer plugin (tested protocol 0.8.25).
   Keep the plugin's internal access to native streams. The installed Dispatcharr 0.35.1 plugin API
   requires an admin account for buffer actions and recording EDL. Use a trusted Kodi device and protect
   its profile and backups. Prefer Off or Local with a less privileged account if this is unacceptable.

## Configure Kodi

1. Enter the HTTPS hostname and port, enable **Use HTTPS** and **Verify SSL certificate**.
2. Enter the normal Dispatcharr username and password. Switch on **Secure remote login**.
   Leave both optional reverse proxy fields blank. On an existing installation clear both under Advanced
   settings in the same save. The client rejects mixed settings and unverified connections.
3. Restart the client. Choose Off, Local or Server-side in the usual Live TV settings.
   The server origin stays bound across restarts. Before switching servers, disable secure remote
   login, clear both optional reverse proxy fields and restart while still pointing at the trusted server.

## What protects each request

- Dispatcharr handles login, refresh, API permissions and WebSocket tokens. Recording media uses the
  account's API key. The example limits login requests by source IP. Empty credentials on protected
  paths are rejected early. Only Dispatcharr can decide whether a supplied credential is valid.
- The addon uses the signed-in profile's Xtream credentials for XMLTV and MPEG-TS live playback.
  Playback uses the numeric channel ID and never falls back to network-only native streaming. The
  local relay resolves credentials on demand. It hands Kodi an opaque loopback URL and refuses live
  stream redirects. The guide keeps its metadata, channel mapping and requested history.
- Catch-up uses a server-issued session. The buffer plugin validates the token on each manifest,
  playlist probe and segment read. Keep the token private. It grants read access to that buffer
  until the buffer is replaced or stopped. The viewer ID keeps a paused session alive.
- Normal login exposes the password endpoint to internet traffic. It removes the independent
  pre-login check. The sample opens specific authenticated PVR operations beyond Dispatcharr's
  [Xtream-only example](https://dispatcharr.github.io/Dispatcharr-Docs/reverse-proxies/).
  A valid admin login has significant powers including plugin actions and settings updates.
  A path filter cannot restrict fields in a JSON body. For stronger isolation keep the authenticated
  API behind a private network or require the optional proxy header. Review access and rate limits after server updates.

## Before switching an existing hostname

Test with the old configuration backed up. Recheck each player's Xtream login, channel IDs,
playlist, XMLTV, artwork, live playback, HLS and catch-up as applicable. This sample covers the
live-TV setup. Review any additional VOD or custom routes separately. Ordinary cached logos are
public. Confirm missing and expired credentials fail, the old native stream path is blocked,
and the public port cannot serve the admin interface or the plugin's private file tree.

Test Kodi with a cold login, refresh, channel changes, real-time updates, timer changes, a recording
and seeking. Check pause, rewind, return to live and cleanup. Verify the old header is absent and logs
contain no secrets. Roll back the client settings and matching proxy rules together if any check fails.
Revoke the old shared secret after all clients have migrated.
