// Mock broker / venue: a FIX 4.4 acceptor that acks, fills, partially fills,
// rejects or ignores orders, with configurable delays. Run one instance as
// the equity broker (leg A) and one as the perps venue (leg B).
//
//   mock_venue --port 9001 --comp BROKER
//   mock_venue --port 9002 --comp PERPVENUE --reject-rate 0.15 --partial-rate 0.2
#include <netinet/in.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <queue>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "og/fix_session.hpp"

using namespace og;

namespace {

volatile std::sig_atomic_t g_stop = 0;

struct Opts {
  uint16_t port = 9001;
  std::string comp = "BROKER";
  uint64_t ack_delay_us = 0, fill_delay_us = 0;
  double reject_rate = 0, partial_rate = 0, silent_rate = 0;
  unsigned seed = 1;
  int cpu = -1;
  bool busy = false, verbose = false;
};

struct MOrder {
  std::string sym, px;
  char side = '1';
  int64_t qty = 0, cum = 0;
  uint64_t venue_id = 0;
  bool open = true;
};

enum class Ev { Ack, Fill, Expire, Reject };

struct Pending {
  uint64_t due;
  size_t client;
  Ev ev;
  uint64_t clordid;
  int64_t qty;
  uint64_t seq = 0;  // tie-break: same-time events fire in the order they were scheduled
  bool operator>(const Pending& o) const { return due != o.due ? due > o.due : seq > o.seq; }
};

struct Client {
  std::unique_ptr<FixSession> s;
  std::unordered_map<uint64_t, MOrder> orders;
  bool alive = true;
};

class Venue {
 public:
  explicit Venue(Opts o) : o_(std::move(o)), rng_(o_.seed) {}

  int run() {
    int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(o_.port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(lfd, 8) != 0) {
      perror("bind/listen");
      return 1;
    }
    fprintf(stderr, "[%s] listening on 127.0.0.1:%u (reject %.0f%%, partial %.0f%%, silent %.0f%%)\n",
            o_.comp.c_str(), o_.port, o_.reject_rate * 100, o_.partial_rate * 100, o_.silent_rate * 100);

    while (!g_stop) {
      int c = accept4(lfd, nullptr, nullptr, SOCK_NONBLOCK);
      if (c >= 0) {
        Client& cl = clients_.emplace_back();
        cl.s = std::make_unique<FixSession>(o_.comp, "", 30);
        cl.s->adopt(c);
        const size_t idx = clients_.size() - 1;
        cl.s->set_handler([this, idx](const FixMsg& m) { on_app(idx, m); });
        if (o_.verbose) fprintf(stderr, "[%s] client connected\n", o_.comp.c_str());
      }
      bool active = false;
      for (Client& cl : clients_) {
        if (!cl.alive) continue;
        int r = cl.s->poll();
        if (r < 0) {
          cl.alive = false;
          if (o_.verbose) fprintf(stderr, "[%s] client gone\n", o_.comp.c_str());
        }
        active |= r > 0;
      }
      const uint64_t now = mono_ns();
      while (!q_.empty() && q_.top().due <= now) {
        Pending p = q_.top();
        q_.pop();
        fire(p);
      }
      if (!o_.busy && !active && (q_.empty() || q_.top().due > now + 200'000)) usleep(50);
    }
    close(lfd);
    return 0;
  }

 private:
  void on_app(size_t ci, const FixMsg& m) {
    Client& cl = clients_[ci];
    const uint64_t now = mono_ns();
    if (m.type() == "D") {
      const uint64_t id = m.get_uint(11);
      MOrder& o = cl.orders[id];
      o.sym = std::string(m.get(55));
      o.px = std::string(m.get(44));
      o.side = m.get_char(54);
      o.qty = m.get_int(38);
      o.venue_id = ++venue_ids_;
      const double r = uni_(rng_);
      if (r < o_.silent_rate) return;  // never answer: exercises the gateway's timeout
      const uint64_t ack_at = now + o_.ack_delay_us * 1000, fill_at = ack_at + o_.fill_delay_us * 1000;
      if (r < o_.silent_rate + o_.reject_rate) {
        push({ack_at, ci, Ev::Reject, id, 0});
        return;
      }
      push({ack_at, ci, Ev::Ack, id, 0});
      if (uni_(rng_) < o_.partial_rate) {
        const int64_t part = o.qty / 2;
        if (part > 0) push({fill_at, ci, Ev::Fill, id, part});
        push({fill_at, ci, Ev::Expire, id, 0});  // IOC: the rest is canceled
      } else {
        push({fill_at, ci, Ev::Fill, id, o.qty});
      }
    } else if (m.type() == "F") {
      const uint64_t orig = m.get_uint(41), cid = m.get_uint(11);
      auto it = cl.orders.find(orig);
      if (it != cl.orders.end() && it->second.open) {
        it->second.open = false;
        exec(cl, it->second, cid, '4', '4', 0, orig);
      } else {
        FixTemplate t = cl.s->make_template("9");
        t.add_static(11, (long long)cid);
        t.add_static(41, (long long)orig);
        t.add_static(39, "8");
        t.add_static(434, "1");
        t.add_static(102, "1");  // too late to cancel
        t.finish();
        cl.s->send(t);
      }
    }
  }

  void push(Pending p) {
    p.seq = ++pq_seq_;
    q_.push(p);
  }

  void fire(const Pending& p) {
    Client& cl = clients_[p.client];
    if (!cl.alive) return;
    auto it = cl.orders.find(p.clordid);
    if (it == cl.orders.end()) return;
    MOrder& o = it->second;
    if (!o.open) return;  // canceled meanwhile
    switch (p.ev) {
      case Ev::Ack: exec(cl, o, p.clordid, '0', '0', 0); break;
      case Ev::Reject:
        o.open = false;
        exec(cl, o, p.clordid, '8', '8', 0, 0, "mock venue: random reject");
        break;
      case Ev::Fill:
        o.cum += p.qty;
        if (o.cum >= o.qty) o.open = false;
        exec(cl, o, p.clordid, 'F', o.cum >= o.qty ? '2' : '1', p.qty);
        break;
      case Ev::Expire:
        o.open = false;
        exec(cl, o, p.clordid, '4', '4', 0);
        break;
    }
  }

  void exec(Client& cl, const MOrder& o, uint64_t clordid, char exec_type, char status, int64_t last_qty,
            uint64_t orig = 0, const char* text = nullptr) {
    FixTemplate t = cl.s->make_template("8");
    t.add_static(37, (long long)o.venue_id);
    t.add_static(17, (long long)++exec_ids_);
    t.add_static(11, (long long)clordid);
    if (orig) t.add_static(41, (long long)orig);
    t.add_static(150, std::string_view(&exec_type, 1));
    t.add_static(39, std::string_view(&status, 1));
    t.add_static(55, o.sym);
    t.add_static(54, std::string_view(&o.side, 1));
    t.add_static(38, (long long)o.qty);
    if (last_qty) {
      t.add_static(32, (long long)last_qty);
      t.add_static(31, o.px);
    }
    t.add_static(151, (long long)(o.open ? o.qty - o.cum : 0));
    t.add_static(14, (long long)o.cum);
    t.add_static(6, o.cum ? std::string_view(o.px) : std::string_view("0"));
    if (text) t.add_static(58, text);
    t.finish();
    cl.s->send(t);
  }

  Opts o_;
  std::mt19937_64 rng_;
  std::uniform_real_distribution<double> uni_{0.0, 1.0};
  std::vector<Client> clients_;
  std::priority_queue<Pending, std::vector<Pending>, std::greater<Pending>> q_;
  uint64_t venue_ids_ = 0, exec_ids_ = 0, pq_seq_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  Opts o;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() { return i + 1 < argc ? argv[++i] : (char*)"0"; };
    if (a == "--port") o.port = uint16_t(atoi(next()));
    else if (a == "--comp") o.comp = next();
    else if (a == "--ack-delay-us") o.ack_delay_us = strtoull(next(), nullptr, 10);
    else if (a == "--fill-delay-us") o.fill_delay_us = strtoull(next(), nullptr, 10);
    else if (a == "--reject-rate") o.reject_rate = atof(next());
    else if (a == "--partial-rate") o.partial_rate = atof(next());
    else if (a == "--silent-rate") o.silent_rate = atof(next());
    else if (a == "--seed") o.seed = unsigned(atoi(next()));
    else if (a == "--cpu") o.cpu = atoi(next());
    else if (a == "--busy") o.busy = true;
    else if (a == "--verbose") o.verbose = true;
    else {
      fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (o.cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(o.cpu, &set);
    sched_setaffinity(0, sizeof set, &set);
  }
  std::signal(SIGINT, [](int) { g_stop = 1; });
  std::signal(SIGTERM, [](int) { g_stop = 1; });
  return Venue(o).run();
}
