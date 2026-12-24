#include "tcp/server.hpp"

#include <utility>
#include <algorithm>

#include "core/net.hpp"

namespace skw {

namespace {
// The other end has closed or the connection broke, with nothing left unread.
bool peerGone(int fd) {
  uint8_t probe;
  const long n = net::recv(fd, &probe, 1, MSG_PEEK);
  return n == 0 || (n < 0 && !net::wouldBlock(net::lastError()));
}
}  // namespace

TcpServer::~TcpServer() { close(); }

bool TcpServer::open(uint16_t port) {
  close();
  listen_ = net::socket(AF_INET);
  if (listen_ < 0) return false;
  net::setListenOptions(listen_);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
      ::listen(listen_, 2) < 0) {
    net::close(listen_);
    listen_ = -1;
    return false;
  }
  socklen_t len = sizeof(addr);
  getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
  boundPort_ = ntohs(addr.sin_port);
  net::setNonBlocking(listen_);
  return true;
}

void TcpServer::close() {
  dropClient();
  if (listen_ >= 0) {
    net::close(listen_);
    listen_ = -1;
  }
  boundPort_ = 0;
}

void TcpServer::dropClient() {
  if (client_ >= 0) {
    net::close(client_);
    client_ = -1;
  }
  txBuf_.clear();  // a fresh client must not inherit a dead one's tail
}

std::vector<uint8_t> TcpServer::poll(size_t maxRead) {
  std::vector<uint8_t> rx;
  if (listen_ < 0) return rx;

  // Accept: first connection wins; extras are closed immediately.
  for (;;) {
    int fd = net::accept(listen_);
    if (fd < 0) break;
    // A client that reconnects at once (the companion app's Connect while
    // connected, or a restart) closes its old socket a moment before the
    // new one arrives, and accept ran BEFORE the read that notices the
    // close - so the newcomer was refused as an "extra" and the app saw
    // a data-socket error. If the current client has already closed (EOF
    // with nothing left unread), drop it and take the newcomer.
    if (client_ >= 0 && peerGone(client_)) dropClient();
    if (client_ < 0) {
      net::setNonBlocking(fd);
      // Includes no SIGPIPE: a client vanishing mid-send must never end
      // the modem process (found by ST2 fault injection).
      net::setStreamOptions(fd);
      client_ = fd;
      ++clientGen_;
    } else {
      net::close(fd);  // one client per port
    }
  }

  if (client_ < 0) return rx;
  flush();  // retry anything the socket could not take last time
  if (client_ < 0) return rx;
  if (maxRead == 0) {
    // Backpressure: read nothing, but still notice an orderly close so a
    // vanished client is not held until the backlog drains.
    if (peerGone(client_)) dropClient();
    return rx;
  }
  uint8_t buf[4096];
  while (rx.size() < maxRead) {
    const size_t want = std::min(sizeof(buf), maxRead - rx.size());
    const long n = net::recv(client_, buf, want);
    if (n > 0) {
      rx.insert(rx.end(), buf, buf + n);
      continue;
    }
    if (n == 0) {  // orderly close
      dropClient();
      break;
    }
    if (net::wouldBlock(net::lastError())) break;
    dropClient();  // error
    break;
  }
  return rx;
}

void TcpServer::send(const std::vector<uint8_t>& bytes) {
  if (client_ < 0 || bytes.empty()) return;
  txBuf_.insert(txBuf_.end(), bytes.begin(), bytes.end());
  flush();
}

// A socket that reports EAGAIN is momentarily full, not broken - a GUI
// companion that pauses for a frame while a bulk transfer lands will do
// this routinely. Dropping the client there cost the application its
// session mid-transfer; instead the remainder is buffered and retried on
// the next poll. The cap is the backstop: a client that genuinely stopped
// reading is disconnected rather than growing the modem's memory without
// bound.
void TcpServer::flush() {
  if (client_ < 0 || txBuf_.empty()) return;
  size_t off = 0;
  while (off < txBuf_.size()) {
    const long n =
        net::send(client_, txBuf_.data() + off, txBuf_.size() - off);
    if (n > 0) {
      off += size_t(n);
      continue;
    }
    if (n < 0 && net::wouldBlock(net::lastError())) break;
    txBuf_.clear();
    dropClient();  // error
    return;
  }
  txBuf_.erase(txBuf_.begin(), txBuf_.begin() + long(off));
  if (txBuf_.size() > kTxBufferCap) {
    txBuf_.clear();
    dropClient();  // client is not reading at all
  }
}

void TcpServer::send(const std::string& s) {
  send(std::vector<uint8_t>(s.begin(), s.end()));
}

void LineBuffer::feed(const std::vector<uint8_t>& bytes) {
  for (uint8_t b : bytes) {
    if (b == '\n') {
      if (dropping_) {           // tail of an oversize line: discard it
        dropping_ = false;
        acc_.clear();
        continue;
      }
      if (!acc_.empty() && acc_.back() == '\r') acc_.pop_back();
      lines_.push_back(std::move(acc_));
      acc_.clear();
    } else if (!dropping_) {
      acc_.push_back(char(b));
      // Oversize line: drop everything up to and including the next
      // newline. Clearing the accumulator alone would let the TAIL of an
      // over-long line be parsed as a command in its own right.
      if (acc_.size() > kMaxLineBytes) {
        acc_.clear();
        dropping_ = true;
      }
    }
  }
}

void LineBuffer::reset() {
  acc_.clear();
  lines_.clear();
  dropping_ = false;
}

std::vector<std::string> LineBuffer::takeLines() {
  auto out = std::move(lines_);
  lines_.clear();
  return out;
}

}  // namespace skw
