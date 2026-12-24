#pragma once
// The few socket calls the modem makes, the same on POSIX and Windows.
// Include in .cpp files only: on Windows it brings in <windows.h>.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string>

namespace skw::net {

#ifdef _WIN32

// Winsock is up before main() and stays up for the process.
struct Startup {
  Startup() {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
  }
};
inline const Startup kStartup{};

// A SOCKET is a kernel handle: its value fits in 32 bits, so it is kept in
// an int like a POSIX descriptor (-1 = none).
inline int socket(int family) {
  const SOCKET s = ::socket(family, SOCK_STREAM, 0);
  return s == INVALID_SOCKET ? -1 : int(s);
}
inline int accept(int fd) {
  const SOCKET s = ::accept(SOCKET(fd), nullptr, nullptr);
  return s == INVALID_SOCKET ? -1 : int(s);
}
inline void close(int fd) { ::closesocket(SOCKET(fd)); }
inline void setNonBlocking(int fd) {
  u_long on = 1;
  ::ioctlsocket(SOCKET(fd), FIONBIO, &on);
}
inline int lastError() { return WSAGetLastError(); }
inline bool wouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINTR; }
inline bool connectPending(int e) {
  return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY;
}
inline std::string errorText(int e) {
  char* msg = nullptr;
  FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                     FORMAT_MESSAGE_IGNORE_INSERTS,
                 nullptr, DWORD(e), 0, reinterpret_cast<char*>(&msg), 0,
                 nullptr);
  std::string s = msg ? msg : "";
  LocalFree(msg);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' ||
                        s.back() == ' ' || s.back() == '.')) {
    s.pop_back();
  }
  return s.empty() ? "error " + std::to_string(e) : s;
}
inline long recv(int fd, void* p, size_t n, int flags = 0) {
  return ::recv(SOCKET(fd), static_cast<char*>(p), int(n), flags);
}
inline long send(int fd, const void* p, size_t n) {
  return ::send(SOCKET(fd), static_cast<const char*>(p), int(n), 0);
}
template <class T>
int setOption(int fd, int level, int name, const T& v) {
  return ::setsockopt(SOCKET(fd), level, name,
                      reinterpret_cast<const char*>(&v), int(sizeof(v)));
}
// SO_REUSEADDR on Windows lets a second program take a port that is in use.
inline void setListenOptions(int fd) {
  setOption(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, int(1));
}
// A refused connect to this computer is retried for two seconds before it is
// reported: ask for the answer at once, as other systems give it.
inline void setLoopbackConnectOptions(int fd) {
  TCP_INITIAL_RTO_PARAMETERS p{};
  p.Rtt = TCP_INITIAL_RTO_UNSPECIFIED_RTT;
  p.MaxSynRetransmissions = TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS;
  DWORD got = 0;
  WSAIoctl(SOCKET(fd), SIO_TCP_INITIAL_RTO, &p, sizeof(p), nullptr, 0, &got,
           nullptr, nullptr);
}
// Waits for a non-blocking connect: 0 = still pending, else finished
// (`error` holds the reason, 0 = connected).
inline int waitConnect(int fd, int waitMs, int& error) {
  fd_set w, x;
  FD_ZERO(&w);
  FD_ZERO(&x);
  FD_SET(SOCKET(fd), &w);
  FD_SET(SOCKET(fd), &x);
  timeval tv{waitMs / 1000, (waitMs % 1000) * 1000};
  const int r = ::select(0, nullptr, &w, &x, &tv);
  if (r == 0) return 0;
  error = r < 0 ? lastError() : 0;
  if (r > 0) {
    int len = sizeof(error);
    ::getsockopt(SOCKET(fd), SOL_SOCKET, SO_ERROR,
                 reinterpret_cast<char*>(&error), &len);
  }
  return 1;
}

#else

inline int socket(int family) { return ::socket(family, SOCK_STREAM, 0); }
inline int accept(int fd) { return ::accept(fd, nullptr, nullptr); }
inline void close(int fd) { ::close(fd); }
inline void setNonBlocking(int fd) {
  const int fl = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}
inline int lastError() { return errno; }
inline bool wouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
inline bool connectPending(int e) { return e == EINPROGRESS || e == EALREADY; }
inline std::string errorText(int e) { return std::strerror(e); }
inline long recv(int fd, void* p, size_t n, int flags = 0) {
  return long(::recv(fd, p, n, flags));
}
inline long send(int fd, const void* p, size_t n) {
#ifdef MSG_NOSIGNAL
  return long(::send(fd, p, n, MSG_NOSIGNAL));  // Linux: no SIGPIPE
#else
  return long(::send(fd, p, n, 0));  // macOS: SO_NOSIGPIPE set at creation
#endif
}
template <class T>
int setOption(int fd, int level, int name, const T& v) {
  return ::setsockopt(fd, level, name, &v, socklen_t(sizeof(v)));
}
inline void setListenOptions(int fd) {
  setOption(fd, SOL_SOCKET, SO_REUSEADDR, int(1));
}
inline void setLoopbackConnectOptions(int) {}
inline int waitConnect(int fd, int waitMs, int& error) {
  pollfd p{fd, POLLOUT, 0};
  const int r = ::poll(&p, 1, waitMs);
  if (r == 0) return 0;
  error = 0;
  socklen_t len = sizeof(error);
  if (r < 0 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
    error = errno;
  }
  return 1;
}

#endif

// Options of every connected socket: no batching of small writes, and no
// SIGPIPE when the other end is gone (macOS; Linux asks per send).
inline void setStreamOptions(int fd) {
  setOption(fd, IPPROTO_TCP, TCP_NODELAY, int(1));
#ifdef SO_NOSIGPIPE
  setOption(fd, SOL_SOCKET, SO_NOSIGPIPE, int(1));
#endif
}

// Reads what is there without waiting, also from a blocking socket.
inline long recvNow(int fd, void* p, size_t n) {
#ifdef _WIN32
  fd_set r;
  FD_ZERO(&r);
  FD_SET(SOCKET(fd), &r);
  timeval tv{0, 0};
  if (::select(0, &r, nullptr, nullptr, &tv) <= 0) {
    WSASetLastError(WSAEWOULDBLOCK);
    return -1;
  }
  return net::recv(fd, p, n);
#else
  return net::recv(fd, p, n, int(MSG_DONTWAIT));
#endif
}

}  // namespace skw::net
