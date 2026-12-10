#pragma once
// FIX 4.4 session layer over TCP: logon, heartbeats, test requests, sequence
// numbers, gap detection and logout. Used by the gateway (initiator) and by
// the mock venue (acceptor).
//
// Resend policy: we never replay old orders. A latency-arb order resent
// seconds later is a different trade, so a ResendRequest is answered with a
// SequenceReset-GapFill. Incoming gaps are detected and logged, but later
// messages are still processed at once, because a late fill is worth more
// than a strictly ordered one.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "og/clock.hpp"
#include "og/fix_parser.hpp"
#include "og/fix_template.hpp"

namespace og {

class FixSession {
 public:
  using AppHandler = std::function<void(const FixMsg&)>;

  FixSession(std::string sender, std::string target, int heartbeat_sec = 30)
      : sender_(std::move(sender)), target_(std::move(target)), hb_ns_(uint64_t(heartbeat_sec) * 1'000'000'000ull),
        hb_sec_(heartbeat_sec) {}
  ~FixSession() { close_fd(); }
  FixSession(const FixSession&) = delete;
  FixSession& operator=(const FixSession&) = delete;

  void set_handler(AppHandler h) { handler_ = std::move(h); }
  void set_quiet(bool q) { quiet_ = q; }

  bool connect(const char* host, uint16_t port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, host, &a.sin_addr);
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
      close_fd();
      return false;
    }
    tune_socket();
    return true;
  }

  // Acceptor side: take over an accepted socket. The counterparty's CompID is
  // learned from its Logon.
  void adopt(int fd) {
    fd_ = fd;
    acceptor_ = true;
    tune_socket();
  }

  int fd() const noexcept { return fd_; }
  bool connected() const noexcept { return fd_ >= 0; }
  bool logged_on() const noexcept { return logged_on_; }
  uint64_t gaps() const noexcept { return gaps_; }
  uint64_t next_out_seq() const noexcept { return out_seq_; }
  const std::string& target() const noexcept { return target_; }

  FixTemplate make_template(std::string_view msg_type) const {
    FixTemplate t;
    t.begin(msg_type, sender_, target_);
    return t;
  }

  // Stamps MsgSeqNum and SendingTime, seals and writes. Hot path.
  bool send(FixTemplate& t, uint64_t now_wall = wall_ns()) noexcept {
    t.put_uint(t.seq_slot(), out_seq_++);
    t.put_time(t.time_slot(), now_wall);
    std::string_view m = t.seal();
    last_send_ns_ = mono_ns();
    return write_all(m.data(), m.size());
  }

  bool logon(bool reset_seq = true) {
    FixTemplate t = make_template("A");
    t.add_static(98, 0);
    t.add_static(108, hb_sec_);
    if (reset_seq) t.add_static(141, "Y");
    t.finish();
    sent_logon_ = true;
    return send(t);
  }

  bool logout(std::string_view text = {}) {
    FixTemplate t = make_template("5");
    if (!text.empty()) t.add_static(58, text);
    t.finish();
    return send(t);
  }

  // Reads what is available and dispatches complete messages. Returns the
  // number of application messages handled, or -1 if the peer disconnected.
  int poll(uint64_t now_mono = mono_ns()) {
    if (fd_ < 0) return -1;
    if (logged_on_ && now_mono - last_send_ns_ > hb_ns_) send_heartbeat({});

    ssize_t r = ::recv(fd_, rbuf_ + rlen_, sizeof rbuf_ - rlen_, MSG_DONTWAIT);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
      close_fd();
      return -1;
    }
    if (r > 0) rlen_ += size_t(r);

    int handled = 0;
    size_t off = 0;
    for (;;) {
      long len = fix_frame(rbuf_ + off, rlen_ - off);
      if (len == 0) break;
      if (len < 0) {
        log("garbled stream, dropping connection");
        close_fd();
        return -1;
      }
      std::string_view m(rbuf_ + off, size_t(len));
      off += size_t(len);
      if (!fix_checksum_ok(m)) {
        log("bad checksum, message ignored");
        continue;
      }
      FixMsg msg;
      if (!msg.parse(m)) continue;
      if (!check_seq(msg)) continue;
      if (handle_admin(msg)) continue;
      if (handler_) handler_(msg);
      ++handled;
    }
    if (off > 0) {
      memmove(rbuf_, rbuf_ + off, rlen_ - off);
      rlen_ -= off;
    }
    return handled;
  }

 private:
  void tune_socket() {
    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // no Nagle batching
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
  }

  bool write_all(const char* p, size_t n) noexcept {
    while (n > 0) {
      ssize_t w = ::send(fd_, p, n, MSG_NOSIGNAL);
      if (w < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;  // socket buffer full: spin
        return false;
      }
      p += w;
      n -= size_t(w);
    }
    return true;
  }

  bool check_seq(const FixMsg& m) {
    const uint64_t seq = m.get_uint(34);
    if (m.type() == "A" && m.get_char(141) == 'Y') in_seq_ = 1;
    if (m.type() == "4") return true;  // SequenceReset is handled in handle_admin
    if (seq > in_seq_) {
      ++gaps_;
      char b[96];
      snprintf(b, sizeof b, "gap: expected %llu got %llu, requesting resend", (unsigned long long)in_seq_,
               (unsigned long long)seq);
      log(b);
      send_resend_request(in_seq_);
      in_seq_ = seq + 1;
      return true;  // process it anyway
    }
    if (seq < in_seq_) {
      if (m.get_char(43) == 'Y') return false;  // possible duplicate we already have
      log("sequence number too low");
      return false;
    }
    ++in_seq_;
    return true;
  }

  bool handle_admin(const FixMsg& m) {
    std::string_view t = m.type();
    if (t.size() != 1) return false;
    switch (t[0]) {
      case 'A':
        if (acceptor_ && target_.empty()) target_ = std::string(m.get(49));
        if (!sent_logon_) logon(false);
        logged_on_ = true;
        return true;
      case '0': return true;                         // Heartbeat
      case '1': send_heartbeat(m.get(112)); return true;  // TestRequest
      case '2': send_gap_fill(); return true;        // ResendRequest
      case '4': in_seq_ = m.get_uint(36); return true;  // SequenceReset
      case '5':
        if (logged_on_) logout();
        logged_on_ = false;
        close_fd();
        return true;
      case '3': log("session-level reject received"); return true;
      default: return false;
    }
  }

  void send_heartbeat(std::string_view test_req_id) {
    FixTemplate t = make_template("0");
    if (!test_req_id.empty()) t.add_static(112, test_req_id);
    t.finish();
    send(t);
  }

  void send_resend_request(uint64_t from) {
    FixTemplate t = make_template("2");
    t.add_static(7, (long long)from);
    t.add_static(16, 0LL);
    t.finish();
    send(t);
  }

  void send_gap_fill() {
    FixTemplate t = make_template("4");
    t.add_static(123, "Y");
    t.add_static(36, (long long)(out_seq_ + 1));
    t.finish();
    send(t);
  }

  void log(const char* s) {
    if (!quiet_) fprintf(stderr, "[fix %s->%s] %s\n", sender_.c_str(), target_.c_str(), s);
  }

  void close_fd() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    logged_on_ = false;
  }

  std::string sender_, target_;
  uint64_t hb_ns_;
  int hb_sec_;
  int fd_ = -1;
  bool acceptor_ = false, sent_logon_ = false, logged_on_ = false, quiet_ = false;
  uint64_t out_seq_ = 1, in_seq_ = 1, gaps_ = 0;
  uint64_t last_send_ns_ = 0;
  AppHandler handler_;
  char rbuf_[1 << 16];
  size_t rlen_ = 0;
};

}  // namespace og
