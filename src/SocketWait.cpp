#include "SocketWait.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <cerrno>
#include <poll.h>
#endif

namespace dispatcharr
{

int WaitForSocketReady(curl_socket_t sockfd, bool forWrite, std::chrono::milliseconds remaining)
{
  if (sockfd == CURL_SOCKET_BAD)
    return -1;
  if (remaining.count() < 0)
    remaining = std::chrono::milliseconds(0);

#ifdef _WIN32
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(sockfd, &fds);
  timeval tv{};
  tv.tv_sec = static_cast<long>(remaining.count() / 1000);
  tv.tv_usec = static_cast<long>((remaining.count() % 1000) * 1000);
  return select(0, forWrite ? nullptr : &fds, forWrite ? &fds : nullptr, nullptr, &tv);
#else
  pollfd pfd{};
  pfd.fd = sockfd;
  pfd.events = forWrite ? POLLOUT : POLLIN;
  // poll() takes an int; no wait here is ever long enough to overflow it, but clamp anyway.
  const long long ms = remaining.count() > 0x7fffffffLL ? 0x7fffffffLL : remaining.count();
  // A handled signal must not permanently disable the playback listener. Retry within
  // the original deadline so repeated signals cannot extend shutdown or socket waits.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  int timeout = static_cast<int>(ms);
  int rc = 0;
  while ((rc = poll(&pfd, 1, timeout)) < 0 && errno == EINTR)
  {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0)
      return 0;
    timeout = static_cast<int>(left.count());
  }
  if (rc > 0 && (pfd.revents & POLLNVAL))
    return -1; // not an open descriptor
  return rc;
#endif
}

} // namespace dispatcharr
