#include "io/ptt.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "core/log.hpp"
#include "core/net.hpp"
#include <cstdlib>
#include <memory>
#include <utility>

namespace skw {
namespace {

// --- NONE / VOX -------------------------------------------------------------
// VOX is not a no-op by accident: the rig derives keying from the audio
// itself, so the modem's job is exactly the lead/tail silence padding the
// burst already carries.
class NullPtt final : public PttDriver {
 public:
  explicit NullPtt(const char* name) : name_(name) {}
  bool key() override { return true; }
  bool unkey() override { return true; }
  bool healthy() const override { return true; }
  const char* name() const override { return name_; }

 private:
  const char* name_;
};

// --- RTS / DTR --------------------------------------------------------------
#ifdef _WIN32
class SerialPtt final : public PttDriver {
 public:
  SerialPtt(const std::string& device, int baud, bool useRts,
            PttOtherLine other)
      : device_(device), baud_(baud), useRts_(useRts), other_(other) {
    open();
  }
  ~SerialPtt() override {
    if (h_ != INVALID_HANDLE_VALUE) {
      lower();
      CloseHandle(h_);
    }
  }

  bool key() override { return set(useRts_ ? SETRTS : SETDTR); }
  bool unkey() override { return lower(); }
  bool healthy() const override { return h_ != INVALID_HANDLE_VALUE; }
  const char* name() const override { return useRts_ ? "RTS" : "DTR"; }
  std::string lastError() const override { return err_; }

 private:
  bool open() {
    if (h_ != INVALID_HANDLE_VALUE) return true;
    if (device_.empty()) {
      err_ = "no ptt_port configured";
      return false;
    }
    // COM10 and up are only reachable through the device namespace.
    const std::string path =
        device_.rfind("\\\\", 0) == 0 ? device_ : "\\\\.\\" + device_;
    h_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                     OPEN_EXISTING, 0, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
      err_ = device_ + ": " + net::errorText(int(GetLastError()));
      return false;
    }
    // No flow control (it would fight us for RTS), and the keying line low:
    // some drivers assert both lines on open.
    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h_, &dcb)) return fail("not a serial port");
    dcb.BaudRate = DWORD(baud_ > 0 ? baud_ : 38400);
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    const bool rtsHigh = !useRts_ && lineHigh(dcb.fRtsControl);
    const bool dtrHigh = useRts_ && lineHigh(dcb.fDtrControl);
    dcb.fRtsControl = rtsHigh ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
    dcb.fDtrControl = dtrHigh ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;
    if (!SetCommState(h_, &dcb)) return fail("set up port");
    if (!EscapeCommFunction(h_, useRts_ ? CLRRTS : CLRDTR)) {
      return fail(useRts_ ? "clear RTS" : "clear DTR");
    }
    err_.clear();
    SKW_INFO("ptt: %s on %s (%d baud)", name(), device_.c_str(), baud_);
    return true;
  }

  // The unused line: the operator's choice, or as the port had it.
  bool lineHigh(DWORD current) const {
    if (other_ == PttOtherLine::Leave) return current != 0;
    return other_ == PttOtherLine::High;
  }

  bool fail(const char* what) {
    err_ = device_ + ": " + what + ": " + net::errorText(int(GetLastError()));
    CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
    return false;
  }

  bool set(DWORD function) {
    if (h_ == INVALID_HANDLE_VALUE && !open()) return false;
    if (EscapeCommFunction(h_, function)) return true;
    return fail("set line");
  }
  // Reopens a failed port too: the worker retries the release, and it must
  // be able to recover a USB serial port that vanished.
  bool lower() { return set(useRts_ ? CLRRTS : CLRDTR); }

  std::string device_;
  int baud_ = 38400;
  bool useRts_ = true;
  PttOtherLine other_ = PttOtherLine::Leave;
  HANDLE h_ = INVALID_HANDLE_VALUE;
  std::string err_;
};
#else
class SerialPtt final : public PttDriver {
 public:
  SerialPtt(const std::string& device, int baud, bool useRts,
            PttOtherLine other)
      : device_(device), baud_(baud), useRts_(useRts), other_(other) {
    open();
  }
  ~SerialPtt() override {
    if (fd_ >= 0) {
      lower();
      ::close(fd_);
    }
  }

  bool key() override { return raise(); }
  bool unkey() override { return lower(); }
  bool healthy() const override { return fd_ >= 0; }
  const char* name() const override { return useRts_ ? "RTS" : "DTR"; }
  std::string lastError() const override { return err_; }

 private:
  static speed_t baudConstant(int baud) {
    switch (baud) {
      case 1200: return B1200;
      case 2400: return B2400;
      case 4800: return B4800;
      case 9600: return B9600;
      case 19200: return B19200;
      case 38400: return B38400;
      case 57600: return B57600;
      case 115200: return B115200;
      default: return B38400;
    }
  }

  bool open() {
    if (fd_ >= 0) return true;
    if (device_.empty()) {
      err_ = "no ptt_port configured";
      return false;
    }
    // O_NONBLOCK also stops open() blocking on carrier detect for a port
    // with no device attached.
    fd_ = ::open(device_.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd_ < 0) {
      err_ = device_ + ": " + std::strerror(errno);
      return false;
    }
    // A serial PTT line needs no data traffic, but the port still has to be
    // in a sane mode: raw, no flow control (hardware flow control would
    // fight us for RTS), local mode so the driver does not drop the lines.
    termios tio{};
    if (tcgetattr(fd_, &tio) == 0) {
      cfmakeraw(&tio);
      tio.c_cflag |= (CLOCAL | CREAD);
      tio.c_cflag &= ~unsigned(CRTSCTS);
      const speed_t sp = baudConstant(baud_);
      cfsetispeed(&tio, sp);
      cfsetospeed(&tio, sp);
      tcsetattr(fd_, TCSANOW, &tio);
    }
    // Some drivers assert both lines on open; start from a known-unkeyed
    // state so a crash-restart cannot leave a transmitter running.
    lower();
    // The other line is the operator's choice (ptt.other_line): raised, it
    // keys an interface that answers to either; lowered, it cuts the power
    // of one that feeds itself from it.
    if (fd_ >= 0 && other_ != PttOtherLine::Leave) {
      int bits = useRts_ ? TIOCM_DTR : TIOCM_RTS;
      if (ioctl(fd_, other_ == PttOtherLine::High ? TIOCMBIS : TIOCMBIC,
                &bits) < 0) {
        fail(useRts_ ? "set DTR" : "set RTS");
        return false;
      }
    }
    if (fd_ < 0) return false;  // lower() found the port unusable
    err_.clear();
    SKW_INFO("ptt: %s on %s (%d baud)", name(), device_.c_str(), baud_);
    return true;
  }

  void fail(const char* what) {
    err_ = device_ + ": " + what + ": " + std::strerror(errno);
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  bool raise() {
    if (fd_ < 0 && !open()) return false;
    int bits = useRts_ ? TIOCM_RTS : TIOCM_DTR;
    if (ioctl(fd_, TIOCMBIS, &bits) < 0) {
      fail("TIOCMBIS");
      return false;
    }
    return true;
  }

  bool lower() {
    // A failed port is reopened here too: the release is what the worker
    // retries, and it must be able to recover a vanished USB serial port.
    if (fd_ < 0 && !open()) return false;
    int bits = useRts_ ? TIOCM_RTS : TIOCM_DTR;
    if (ioctl(fd_, TIOCMBIC, &bits) < 0) {
      fail("TIOCMBIC");
      return false;
    }
    return true;
  }

  std::string device_;
  int baud_ = 38400;
  bool useRts_ = true;
  PttOtherLine other_ = PttOtherLine::Leave;
  int fd_ = -1;
  std::string err_;
};
#endif  // _WIN32

// --- TCP --------------------------------------------------------------------
// `KEY\n` / `UNKEY\n` to a companion-app PTT server (INTERFACES.md). The
// socket is non-blocking throughout: this runs on the audio worker thread.
struct Endpoint {
  int family = 0;
  socklen_t len = 0;
  sockaddr_storage addr{};
};

class TcpPtt final : public PttDriver {
 public:
  TcpPtt(const std::string& target, uint16_t defaultPort) {
    const size_t colon = target.rfind(':');
    if (colon != std::string::npos && colon > 0) {
      host_ = target.substr(0, colon);
      port_ = uint16_t(std::atoi(target.c_str() + colon + 1));
    } else {
      host_ = target;
      port_ = defaultPort;
    }
    if (host_.empty()) host_ = "127.0.0.1";
    connectSocket();
  }
  ~TcpPtt() override {
    if (fd_ >= 0) {
      if (connecting_) connected(kConnectWaitMs);
      send("UNKEY\n");
      net::close(fd_);
    }
  }

  bool key() override { return send("KEY\n"); }
  bool unkey() override { return send("UNKEY\n"); }
  bool healthy() const override { return fd_ >= 0; }
  const char* name() const override { return "TCP"; }
  std::string lastError() const override { return err_; }

 private:
  // Name lookup can block for the resolver's timeout, and every call here
  // runs on the modem worker (the release retry four times a second): it
  // happens on a thread of its own, which owns its state jointly and may
  // outlive the driver.
  struct Lookup {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::vector<Endpoint> found;
  };

  // Fills addrs_, waiting at most kConnectWaitMs for an answer; one still
  // outstanding is picked up by a later call.
  bool resolve() {
    if (!addrs_.empty()) return true;
    if (!lookup_) {
      lookup_ = std::make_shared<Lookup>();
      std::thread([l = lookup_, host = host_, port = std::to_string(port_)] {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        std::vector<Endpoint> found;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) == 0) {
          for (const addrinfo* a = res; a; a = a->ai_next) {
            if (a->ai_addrlen > sizeof(sockaddr_storage)) continue;
            Endpoint e;
            e.family = a->ai_family;
            e.len = socklen_t(a->ai_addrlen);
            std::memcpy(&e.addr, a->ai_addr, a->ai_addrlen);
            found.push_back(e);
          }
          freeaddrinfo(res);
        }
        std::lock_guard lock(l->m);
        l->found = std::move(found);
        l->done = true;
        l->cv.notify_all();
      }).detach();
    }
    {
      std::unique_lock lock(lookup_->m);
      if (!lookup_->cv.wait_for(lock,
                                std::chrono::milliseconds(kConnectWaitMs),
                                [&] { return lookup_->done; })) {
        err_ = host_ + ": name lookup in progress";
        return false;
      }
      addrs_ = lookup_->found;
    }
    lookup_.reset();
    next_ = 0;
    if (addrs_.empty()) {
      err_ = host_ + ": name resolution failed";
      return false;
    }
    return true;
  }

  // Tries the name's addresses in turn: `localhost` is ::1 first on many
  // systems, and a server listening on 127.0.0.1 alone was never reached.
  bool connectSocket() {
    if (fd_ >= 0) return true;
    if (!resolve()) return false;
    while (next_ < addrs_.size()) {
      if (startConnect(addrs_[next_++])) return true;
      if (fd_ >= 0) return false;  // in progress: finished by later calls
    }
    addrs_.clear();  // all refused: look the name up afresh next time
    return false;
  }

  static bool isLoopback(const Endpoint& e) {
    if (e.family == AF_INET) {
      sockaddr_in a;
      std::memcpy(&a, &e.addr, sizeof(a));
      return (ntohl(a.sin_addr.s_addr) >> 24) == 127;
    }
    sockaddr_in6 a;
    std::memcpy(&a, &e.addr, sizeof(a));
    return e.family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&a.sin6_addr);
  }

  bool startConnect(const Endpoint& e) {
    int fd = net::socket(e.family);
    if (fd < 0) {
      err_ = "socket: " + net::errorText(net::lastError());
      return false;
    }
    // A remote or dead endpoint must not stall the worker, so the socket
    // goes non-blocking first. The connect is then given a short bounded
    // wait (localhost completes at once); if still in progress it is
    // finished by later calls (connected()). Sending on a socket whose
    // connect has not completed fails with ENOTCONN - which used to tear
    // the fresh socket down again, so a reconnect could never succeed.
    net::setNonBlocking(fd);
    if (isLoopback(e)) net::setLoopbackConnectOptions(fd);
    const int rc =
        ::connect(fd, reinterpret_cast<const sockaddr*>(&e.addr), e.len);
    const int e2 = rc < 0 ? net::lastError() : 0;
    if (rc < 0 && !net::connectPending(e2)) {
      err_ = host_ + ":" + std::to_string(port_) + ": " + net::errorText(e2);
      net::close(fd);
      return false;
    }
    connecting_ = rc < 0;
    net::setStreamOptions(fd);
    fd_ = fd;
    err_.clear();
    if (connecting_) return connected(kConnectWaitMs);
    next_ = 0;
    SKW_INFO("ptt: TCP keying to %s:%u", host_.c_str(), unsigned(port_));
    return true;
  }

  // The server closing its end is only visible to a read: the first write
  // afterwards still succeeds locally, so a KEY to a server that had
  // restarted vanished without an error.
  bool peerClosed() {
    if (fd_ < 0 || connecting_) return false;
    char buf[64];
    for (;;) {
      const long n = net::recv(fd_, buf, sizeof(buf));
      if (n > 0) continue;  // replies are not part of the protocol
      const int e = net::lastError();
      return n == 0 || (!net::wouldBlock(e) && e != EINTR);
    }
  }

  // Completes an in-progress connect: true once established. Waits at
  // most `waitMs`; a refused/failed connect closes the socket.
  bool connected(int waitMs) {
    if (fd_ < 0) return false;
    if (!connecting_) return true;
    int soErr = 0;
    if (net::waitConnect(fd_, waitMs, soErr) == 0) {
      err_ = "ptt server connect in progress";
      return false;
    }
    if (soErr != 0) {
      err_ = host_ + ":" + std::to_string(port_) + ": " +
             net::errorText(soErr);
      net::close(fd_);
      fd_ = -1;
      connecting_ = false;
      return false;
    }
    connecting_ = false;
    next_ = 0;
    SKW_INFO("ptt: TCP keying to %s:%u", host_.c_str(), unsigned(port_));
    return true;
  }

  bool send(const char* line) {
    if (peerClosed()) {
      net::close(fd_);
      fd_ = -1;
    }
    if (fd_ < 0 && !connectSocket()) return false;
    if (!connected(0)) return false;  // caller retries (worker unkey retry)
    const size_t len = std::strlen(line);
    const long n = net::send(fd_, line, len);
    const int e = n < 0 ? net::lastError() : 0;
    if (n == long(len)) return true;
    if (n < 0 && net::wouldBlock(e)) {
      // A PTT server that is not draining a 6-byte write is broken; treat
      // it as failed rather than buffering keying commands.
      err_ = "ptt server not accepting writes";
      return false;
    }
    err_ = "send: " + net::errorText(e);
    net::close(fd_);
    fd_ = -1;
    return false;
  }

  static constexpr int kConnectWaitMs = 100;
  std::string host_;
  uint16_t port_ = 0;
  std::vector<Endpoint> addrs_;      // of host_; empty = look it up
  size_t next_ = 0;                  // next of addrs_ to try
  std::shared_ptr<Lookup> lookup_;   // outstanding name lookup
  int fd_ = -1;
  bool connecting_ = false;
  std::string err_;
};

}  // namespace

std::unique_ptr<PttDriver> makePttDriver(PttMethod method,
                                         const std::string& target,
                                         int baud, PttOtherLine otherLine) {
  switch (method) {
    case PttMethod::Rts:
      return std::make_unique<SerialPtt>(target, baud, /*useRts=*/true,
                                         otherLine);
    case PttMethod::Dtr:
      return std::make_unique<SerialPtt>(target, baud, /*useRts=*/false,
                                         otherLine);
    case PttMethod::Vox:
      return std::make_unique<NullPtt>("VOX");
    case PttMethod::Tcp:
      return std::make_unique<TcpPtt>(target, kPttTcpDefaultPort);
    case PttMethod::None:
      break;
  }
  return std::make_unique<NullPtt>("NONE");
}

}  // namespace skw
