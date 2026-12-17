// bare - an agent harness with no system prompt, no TUI, no safeguards.
//
//   bare "fix this"
//
// The model gets your prompt and one tool (bash). Nothing else. It runs until it answers
// without calling a tool. The final answer goes to stdout. Config: see README.md.
//
// Speed: one libcurl handle for the whole run (keep-alive, HTTP/2), the request body is
// appended to instead of rebuilt, tool calls from one turn run in parallel, commands start
// with posix_spawn, and process exit is seen through a pidfd (no polling, no waiting on
// pipes that background jobs hold open).

#include <curl/curl.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern char** environ;
using std::string;
using std::string_view;

static constexpr char HEX[] = "0123456789abcdef";

static inline void append_num(string& out, long long v) {
  char buf[32];
  auto [ptr, ec] = std::to_chars(buf, buf + sizeof buf, v);
  out.append(buf, ptr - buf);
}

static inline void append_unum(string& out, size_t v) {
  char buf[32];
  auto [ptr, ec] = std::to_chars(buf, buf + sizeof buf, v);
  out.append(buf, ptr - buf);
}

// ---------- JSON ----------

struct J {
  enum T : uint8_t { Null, Bool, Num, Str, Arr, Obj };
  T t = Null;
  bool b = false;
  union {
    string s;                             // Str: text. Num: the number as written.
    std::vector<J> a;                     // Arr
    std::vector<std::pair<string, J>> o;  // Obj, insertion order
  };

  J() noexcept : t(Null) {}
  ~J() { destroy(); }
  J(const J&) = delete;
  J& operator=(const J&) = delete;
  void move_from(J&& x) noexcept {
    t = x.t; b = x.b;
    if (t == Num || t == Str) new (&s) string(std::move(x.s));
    else if (t == Arr) new (&a) std::vector<J>(std::move(x.a));
    else if (t == Obj) new (&o) std::vector<std::pair<string, J>>(std::move(x.o));
    x.destroy();
    x.t = Null;
  }
  J(J&& x) noexcept { move_from(std::move(x)); }
  J& operator=(J&& x) noexcept {
    if (this != &x) { destroy(); move_from(std::move(x)); }
    return *this;
  }
  void destroy() noexcept {
    if (t == Num || t == Str) s.~basic_string();
    else if (t == Arr) a.~vector();
    else if (t == Obj) o.~vector();
  }

  static J boolean(bool v) { J j; j.t = Bool; j.b = v; return j; }
  static J str(string v) { J j; j.t = Str; new (&j.s) string(std::move(v)); return j; }
  static J arr() { J j; j.t = Arr; new (&j.a) std::vector<J>(); return j; }
  static J obj() { J j; j.t = Obj; new (&j.o) std::vector<std::pair<string, J>>(); return j; }
  J& set(string k, J v) { o.emplace_back(std::move(k), std::move(v)); return *this; }
  J& push(J v) { a.push_back(std::move(v)); return *this; }

  J* get(string_view k) {
    if (t != Obj) return nullptr;
    for (auto& [key, v] : o) if (key == k) return &v;
    return nullptr;
  }
  const J* get(string_view k) const {
    if (t != Obj) return nullptr;
    for (auto& [key, v] : o) if (key == k) return &v;
    return nullptr;
  }
  const string* str_ptr(string_view k) const {
    const J* v = get(k);
    return v && v->t == Str ? &v->s : nullptr;
  }
  string_view view(string_view k) const {
    const string* p = str_ptr(k);
    return p ? string_view(*p) : string_view{};
  }
};

static void put_utf8(string& out, unsigned cp) {
  if (cp < 0x80) out += char(cp);
  else if (cp < 0x800) { out += char(0xC0 | cp >> 6); out += char(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) { out += char(0xE0 | cp >> 12); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
  else { out += char(0xF0 | cp >> 18); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
}

struct Parser {
  const char* p;
  size_t n;
  size_t i = 0;
  string err;
  explicit Parser(string_view sv) : p(sv.data()), n(sv.size()) {}
  bool fail(const char* m) {
    if (err.empty()) { err = string("json: ") + m + " at "; append_unum(err, i); }
    return false;
  }
  void ws() {
    while (i < n) {
      unsigned char c = p[i];
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
      i++;
    }
  }
  bool hex4(unsigned& v) {
    if (i + 4 > n) return fail("short \\u");
    v = 0;
    for (int k = 0; k < 4; k++) {
      unsigned char c = p[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else return fail("bad hex");
    }
    return true;
  }
  static inline size_t scan_str(const char* p, size_t i, size_t n) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (i + 8 <= n) {
      uint64_t w;
      memcpy(&w, p + i, 8);
      uint64_t q = w ^ 0x2222222222222222ULL;
      uint64_t b = w ^ 0x5C5C5C5C5C5C5C5CULL;
      uint64_t m = (((q - 0x0101010101010101ULL) & ~q) | ((b - 0x0101010101010101ULL) & ~b)) & 0x8080808080808080ULL;
      if (m) return i + (unsigned(std::countr_zero(m)) >> 3);
      i += 8;
    }
#endif
    while (i < n && p[i] != '"' && p[i] != '\\') i++;
    return i;
  }
  bool string_(string& out) {
    i++;  // opening quote
    size_t first = scan_str(p, i, n);
    if (first >= n) return fail("unterminated string");
    if (p[first] == '"') {
      out.assign(p + i, first - i);
      i = first + 1;
      return true;
    }
    out.assign(p + i, first - i);
    i = first;
    for (;;) {
      i++;  // consume '\'
      if (i >= n) return fail("bad escape");
      char e = p[i++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          unsigned cp;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n && p[i] == '\\' && p[i + 1] == 'u') {
            size_t save = i;
            i += 2;
            unsigned lo;
            if (!hex4(lo)) return false;
            if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            else i = save;
          }
          put_utf8(out, cp);
          break;
        }
        default: return fail("bad escape");
      }
      size_t nxt = scan_str(p, i, n);
      if (nxt >= n) return fail("unterminated string");
      out.append(p + i, nxt - i);
      if (p[nxt] == '"') { i = nxt + 1; return true; }
      i = nxt;
    }
  }
  bool value(J& out) {
    ws();
    if (i >= n) return fail("unexpected end");
    switch (p[i]) {
      case '{': {
        out = J::obj();
        i++; ws();
        if (i < n && p[i] == '}') { i++; return true; }
        out.o.reserve(4);
        for (;;) {
          ws();
          if (i >= n || p[i] != '"') return fail("expected key");
          string k;
          if (!string_(k)) return false;
          ws();
          if (i >= n || p[i] != ':') return fail("expected :");
          i++;
          J v;
          if (!value(v)) return false;
          out.set(std::move(k), std::move(v));
          ws();
          if (i < n && p[i] == ',') { i++; continue; }
          if (i < n && p[i] == '}') { i++; return true; }
          return fail("expected , or }");
        }
      }
      case '[': {
        out = J::arr();
        i++; ws();
        if (i < n && p[i] == ']') { i++; return true; }
        for (;;) {
          J v;
          if (!value(v)) return false;
          out.push(std::move(v));
          ws();
          if (i < n && p[i] == ',') { i++; continue; }
          if (i < n && p[i] == ']') { i++; return true; }
          return fail("expected , or ]");
        }
      }
      case '"': {
        string s;
        if (!string_(s)) return false;
        out = J::str(std::move(s));
        return true;
      }
      case 't':
        if (i + 4 <= n && memcmp(p + i, "true", 4) == 0) { i += 4; out = J::boolean(true); return true; }
        return fail("unexpected character");
      case 'f':
        if (i + 5 <= n && memcmp(p + i, "false", 5) == 0) { i += 5; out = J::boolean(false); return true; }
        return fail("unexpected character");
      case 'n':
        if (i + 4 <= n && memcmp(p + i, "null", 4) == 0) { i += 4; out = J{}; return true; }
        return fail("unexpected character");
      default: {
        size_t st = i;
        while (i < n) {
          unsigned char c = p[i];
          if ((c >= '0' && c <= '9') || c == '-' || c == '.' || c == 'e' || c == 'E' || c == '+') i++;
          else break;
        }
        if (st == i) return fail("unexpected character");
        out.destroy();
        out.t = J::Num;
        new (&out.s) string(p + st, i - st);
        return true;
      }
    }
  }
};

static bool parse_json(string_view s, J& out, string& err) {
  Parser ps(s);
  if (!ps.value(out)) { out = J{}; err = std::move(ps.err); return false; }
  ps.ws();
  if (ps.i != s.size()) { out = J{}; ps.fail("trailing data"); err = std::move(ps.err); return false; }
  return true;
}

// Appends s as a JSON string. Bytes that are not valid UTF-8 become U+FFFD so the body is always valid JSON.
static void dump_string(string_view s, string& out) {
  size_t need = out.size() + s.size() + 2;
  if (need > out.capacity()) out.reserve(std::max(need, out.capacity() * 2));
  out += '"';
  const char* p = s.data();
  size_t n = s.size();
  for (size_t i = 0; i < n;) {
    unsigned char c = p[i];
    if (c >= 0x20 && c < 0x80 && c != '"' && c != '\\') {  // plain ASCII run
      size_t st = i;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      while (i + 8 <= n) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        uint64_t hi = w & 0x8080808080808080ULL;
        uint64_t lt20 = (w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL;
        uint64_t q = w ^ 0x2222222222222222ULL;
        uint64_t has_q = (q - 0x0101010101010101ULL) & ~q;
        uint64_t bs = w ^ 0x5C5C5C5C5C5C5C5CULL;
        uint64_t has_bs = (bs - 0x0101010101010101ULL) & ~bs;
        uint64_t m = hi | lt20 | ((has_q | has_bs) & 0x8080808080808080ULL);
        if (m) { i += unsigned(std::countr_zero(m)) >> 3; break; }
        i += 8;
      }
      if (i + 8 > n) {
        while (i < n) {
          unsigned char d = p[i];
          if (d < 0x20 || d >= 0x80 || d == '"' || d == '\\') break;
          i++;
        }
      }
#else
      while (i < n) {
        unsigned char d = p[i];
        if (d < 0x20 || d >= 0x80 || d == '"' || d == '\\') break;
        i++;
      }
#endif
      out.append(p + st, i - st);
    } else if (c == '"') { out.append("\\\"", 2); i++; }
    else if (c == '\\') { out.append("\\\\", 2); i++; }
    else if (c == '\n') { out.append("\\n", 2); i++; }
    else if (c == '\r') { out.append("\\r", 2); i++; }
    else if (c == '\t') { out.append("\\t", 2); i++; }
    else if (c < 0x20) { char buf[6] = {'\\', 'u', '0', '0', HEX[c >> 4], HEX[c & 15]}; out.append(buf, 6); i++; }
    else {
      int len = 0;
      unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte (rejects overlong forms and surrogates)
      if (c >= 0xC2 && c <= 0xDF) len = 2;
      else if (c >= 0xE0 && c <= 0xEF) { len = 3; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
      else if (c >= 0xF0 && c <= 0xF4) { len = 4; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
      bool ok = len && i + len <= n;
      if (ok) { unsigned char b1 = p[i + 1]; ok = b1 >= lo && b1 <= hi; }
      for (int k = 2; ok && k < len; k++) ok = (static_cast<unsigned char>(p[i + k]) & 0xC0) == 0x80;
      if (ok) { out.append(p + i, len); i += len; }
      else { out.append("\xEF\xBF\xBD", 3); i++; }
    }
  }
  out += '"';
}

static void dump(const J& j, string& out) {
  switch (j.t) {
    case J::Null: out += "null"; break;
    case J::Bool: out += j.b ? "true" : "false"; break;
    case J::Num: out += j.s; break;
    case J::Str: dump_string(j.s, out); break;
    case J::Arr:
      out += '[';
      for (size_t k = 0; k < j.a.size(); k++) { if (k) out += ','; dump(j.a[k], out); }
      out += ']';
      break;
    case J::Obj:
      out += '{';
      for (size_t k = 0; k < j.o.size(); k++) {
        if (k) out += ',';
        dump_string(j.o[k].first, out);
        out += ':';
        dump(j.o[k].second, out);
      }
      out += '}';
      break;
  }
}

// ---------- config ----------

// KEY=VALUE lines from ~/.config/bare/config and ~/.config/bare/env. BARE_<KEY> in the environment wins.
static std::vector<std::pair<string, string>> g_conf;

static string_view trim(string_view s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == string_view::npos) return {};
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

static void set_conf(string k, string v) {
  for (auto& [ek, ev] : g_conf) {
    if (ek == k) { ev = std::move(v); return; }
  }
  g_conf.emplace_back(std::move(k), std::move(v));
}

static void load_file(const string& path) {
  FILE* f = fopen(path.c_str(), "r");
  if (!f) return;
  char line[16384];
  while (fgets(line, sizeof line, f)) {
    string_view l = trim(line);
    if (l.empty() || l[0] == '#') continue;
    if (l.starts_with("export ")) l = trim(l.substr(7));
    size_t eq = l.find('=');
    if (eq == string_view::npos) continue;
    string_view kv = trim(l.substr(0, eq)), vv = trim(l.substr(eq + 1));
    string k(kv);
    for (auto& ch : k) ch = char(toupper((unsigned char)ch));
    if (k.starts_with("BARE_")) k.erase(0, 5);
    if (vv.size() >= 2 && (vv[0] == '"' || vv[0] == '\'') && vv.back() == vv[0]) vv = vv.substr(1, vv.size() - 2);
    set_conf(std::move(k), string(vv));
  }
  fclose(f);
}

static string cfg(string_view k) {
  string env_k("BARE_");
  env_k.append(k);
  if (const char* v = getenv(env_k.c_str())) return v;
  for (auto& [ek, ev] : g_conf) if (ek == k) return ev;
  return "";
}

// ---------- tool execution ----------

static long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static long long steady_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static int g_devnull = -1;
static posix_spawnattr_t g_spawn_attr;
static bool g_spawn_attr_init = false;

static void* bg_drain(void* arg) {
  int fd = int(intptr_t(arg));
  char b[32768];
  while (read(fd, b, sizeof b) > 0);
  close(fd);
  return nullptr;
}

static void spawn_bg_drain(int fd) {
  fcntl(fd, F_SETFL, 0);
  pthread_t th;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, std::max<size_t>(size_t(PTHREAD_STACK_MIN) + 65536, 131072));
  if (pthread_create(&th, &attr, bg_drain, reinterpret_cast<void*>(intptr_t(fd))) != 0) close(fd);
  pthread_attr_destroy(&attr);
}

struct Job {
  pid_t pid = -1;
  int out = -1, pidfd = -1;
  bool exited = false, timed_out = false;
  string head, tail;
  size_t tail_pos = 0, total = 0;
  int code = 0;
};

static constexpr size_t KEEP = 15000;  // output kept from each end of a long result

static void collect(Job& j, const char* b, size_t n) {
  j.total += n;
  if (j.head.size() < KEEP) {
    size_t k = std::min(n, KEEP - j.head.size());
    j.head.append(b, k);
    b += k; n -= k;
  }
  if (!n) return;
  if (n >= KEEP) {
    j.tail.assign(b + (n - KEEP), KEEP);
    j.tail_pos = 0;
    return;
  }
  if (j.tail.size() < KEEP) {
    size_t room = KEEP - j.tail.size();
    size_t k = std::min(n, room);
    j.tail.append(b, k);
    b += k; n -= k;
    if (!n) return;
  }
  // j.tail is full (KEEP bytes): ring-overwrite at j.tail_pos
  size_t first = std::min(n, KEEP - j.tail_pos);
  memcpy(j.tail.data() + j.tail_pos, b, first);
  if (n > first) memcpy(j.tail.data(), b + first, n - first);
  j.tail_pos = (j.tail_pos + n) % KEEP;
}

static void start(Job& j, const char* cmd) {
  int p[2];
  if (pipe2(p, O_CLOEXEC)) { j.exited = true; j.code = 127; return; }
  fcntl(p[0], F_SETFL, O_NONBLOCK);  // read end only: the child's write end stays blocking
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  if (g_devnull >= 0) posix_spawn_file_actions_adddup2(&fa, g_devnull, 0);
  else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, p[1], 1);
  posix_spawn_file_actions_adddup2(&fa, p[1], 2);
  char* av[] = {const_cast<char*>("sh"), const_cast<char*>("-c"), const_cast<char*>(cmd), nullptr};
  int rc = posix_spawn(&j.pid, "/bin/sh", &fa, g_spawn_attr_init ? &g_spawn_attr : nullptr, av, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(p[1]);
  if (rc) { close(p[0]); j.exited = true; j.code = 127; return; }
  j.out = p[0];
  j.pidfd = int(syscall(SYS_pidfd_open, j.pid, 0));
}

static void drain(Job& j, int max_chunks) {
  char buf[65536];
  for (int c = 0; j.out >= 0 && c < max_chunks;) {
    ssize_t n = read(j.out, buf, sizeof buf);
    if (n > 0) { collect(j, buf, size_t(n)); c++; continue; }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno == EAGAIN) return;
    close(j.out); j.out = -1;  // EOF or error
  }
}

static void reap(Job& j) {
  int st = 0;
  waitpid(j.pid, &st, 0);
  j.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  j.exited = true;
  // Once the shell exited, at most the 64KB pipe buffer remains unless a live background writer is flooding it.
  drain(j, 4);
  if (j.out >= 0) {  // a background process still holds the pipe: keep it open and discard its output
    spawn_bg_drain(j.out);
    j.out = -1;
  }
  if (j.pidfd >= 0) { close(j.pidfd); j.pidfd = -1; }
}

// Runs every job to completion at once. A job is done when its shell exits, even if a background
// process still holds the pipe open. Jobs still running after limit_ms (0 = no limit) are killed.
static void run_all(std::vector<Job>& jobs, long long limit_ms) {
  long long deadline = limit_ms ? steady_ms() + limit_ms : 0;
  constexpr size_t STACK_JOBS = 8;
  pollfd sfds[STACK_JOBS * 2];
  std::pair<Job*, bool> swho[STACK_JOBS * 2];
  std::vector<pollfd> vfds;
  std::vector<std::pair<Job*, bool>> vwho;
  pollfd* fds = sfds;
  std::pair<Job*, bool>* who = swho;
  if (jobs.size() > STACK_JOBS) {
    vfds.resize(jobs.size() * 2);
    vwho.resize(jobs.size() * 2);
    fds = vfds.data();
    who = vwho.data();
  }
  for (;;) {
    size_t nfds = 0;
    for (auto& j : jobs) {
      if (j.exited || j.pid < 0) continue;  // not started yet
      if (j.out >= 0) { fds[nfds] = {j.out, POLLIN, 0}; who[nfds++] = {&j, false}; }
      if (j.pidfd >= 0) { fds[nfds] = {j.pidfd, POLLIN, 0}; who[nfds++] = {&j, true}; }
      else if (j.out < 0) reap(j);  // no pidfd and the pipe closed: the shell is on its way out
    }
    if (!nfds) return;
    int timeout_ms = limit_ms ? int(std::max(0LL, deadline - steady_ms())) : -1;
    int r = poll(fds, nfds, timeout_ms);
    if (r < 0) { if (errno == EINTR) continue; return; }
    if (r == 0) {  // deadline passed
      for (auto& j : jobs) if (!j.exited && j.pid > 0) { kill(j.pid, SIGKILL); j.timed_out = true; reap(j); }
      continue;
    }
    for (size_t k = 0; k < nfds; k++) {
      if (!fds[k].revents) continue;
      Job& j = *who[k].first;
      if (j.exited) continue;
      if (who[k].second) reap(j);
      else {
        drain(j, (jobs.size() == 1 && !limit_ms) ? INT_MAX : 64);
        if (j.out < 0 && j.pidfd < 0) reap(j);
      }
    }
  }
}

static string result(Job& j, long long timeout_s) {
  size_t dropped = j.total - j.head.size() - j.tail.size();
  string out = std::move(j.head);
  out.reserve(out.size() + j.tail.size() + 96);
  if (dropped) {
    out += "\n[... ";
    append_unum(out, dropped);
    out += " bytes omitted ...]\n";
  }
  if (!j.tail.empty()) {
    out.append(j.tail, j.tail_pos, j.tail.size() - j.tail_pos);
    out.append(j.tail, 0, j.tail_pos);
  }
  if (j.timed_out) {
    out += "\n[timed out after ";
    append_num(out, timeout_s);
    out += "s]";
  }
  out += "\n[exit ";
  append_num(out, j.code);
  out += ']';
  return out;
}

// ---------- HTTP ----------

static size_t on_data(char* p, size_t s, size_t n, void* u) {
  static_cast<string*>(u)->append(p, s * n);
  return s * n;
}

// ---------- main ----------

static int g_log_fd = -1;
static string g_log_buf;

static void log_start(string_view type) {
  g_log_buf.clear();
  g_log_buf += R"({"type":")";
  g_log_buf += type;
  g_log_buf += '"';
}
static void log_key(string_view k) { g_log_buf += ",\""; g_log_buf += k; g_log_buf += "\":"; }
static void log_str(string_view k, string_view v) { log_key(k); dump_string(v, g_log_buf); }
static void log_num(string_view k, long long v) { log_key(k); append_num(g_log_buf, v); }

static void log_end() {
  g_log_buf += "}\n";
  const char* p = g_log_buf.data();
  size_t rem = g_log_buf.size();
  while (rem) {
    ssize_t w = write(g_log_fd, p, rem);
    if (w > 0) { p += w; rem -= size_t(w); }
    else if (errno != EINTR) break;
  }
}

static string new_id() {  // random UUID (v4)
  unsigned char b[16] = {0};
  if (getrandom(b, 16, 0) != 16) memset(b, 0, 16);
  b[6] = (b[6] & 0x0F) | 0x40; b[8] = (b[8] & 0x3F) | 0x80;
  string out;
  out.reserve(36);
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
    out += HEX[b[i] >> 4];
    out += HEX[b[i] & 15];
  }
  return out;
}

static constexpr char TOOLS[] =
    R"([{"type":"function","function":{"name":"bash","description":"Run a shell command. Returns combined stdout and stderr, then the exit code.","parameters":{"type":"object","properties":{"command":{"type":"string"}},"required":["command"]}}}])";

[[noreturn]] static void die(const string& m) { fprintf(stderr, "bare: %s\n", m.c_str()); exit(1); }

int main(int argc, char** argv) {
  if (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
    puts("usage: bare \"prompt\" (or pipe the prompt on stdin)\nconfig: ~/.config/bare/config and ~/.config/bare/env, keys BASE_URL MODEL EFFORT API_KEY LOG VERBOSE");
    return 0;
  }
  // prompt: the arguments, or stdin when there are none
  string prompt;
  for (int i = 1; i < argc; i++) { if (i > 1) prompt += ' '; prompt += argv[i]; }
  if (prompt.empty() && !isatty(0)) {
    char buf[65536];
    ssize_t n;
    while ((n = read(0, buf, sizeof buf)) > 0) prompt.append(buf, size_t(n));
  }
  if (prompt.empty()) { fprintf(stderr, "usage: bare \"prompt\"\n"); return 2; }

  string dir;
  if (const char* v = getenv("BARE_DIR")) dir = v;
  else if (const char* x = getenv("XDG_CONFIG_HOME"); x && *x) dir = string(x) + "/bare";
  else if (const char* h = getenv("HOME")) dir = string(h) + "/.config/bare";
  load_file(dir + "/config");
  load_file(dir + "/env");

  string base = cfg("BASE_URL"), model = cfg("MODEL"), effort = cfg("EFFORT"), key = cfg("API_KEY");
  string log_path = cfg("LOG"), verbose_str = cfg("VERBOSE");
  bool verbose = !verbose_str.empty() && verbose_str != "0";
  auto num = [](string_view k, long d) { string s = cfg(k); return s.empty() ? d : atol(s.c_str()); };
  long cmd_to = num("CMD_TIMEOUT", 0), http_to = num("HTTP_TIMEOUT", 0), max_steps = num("MAX_STEPS", 0);
  bool seq = cfg("PARALLEL") == "0";
  // Keep the key (and the rest of bare's settings) out of the environment the model's commands inherit.
  std::vector<string> drop;
  for (char** e = environ; *e; e++) if (!strncmp(*e, "BARE_", 5)) drop.emplace_back(*e, strcspn(*e, "="));
  for (auto& k : drop) unsetenv(k.c_str());

  if (base.empty() || model.empty()) die("set BASE_URL and MODEL in " + dir + "/config (see README)");
  while (!base.empty() && base.back() == '/') base.pop_back();
  string url = base + "/chat/completions";
  bool send_effort = !effort.empty() && effort != "none";
  signal(SIGPIPE, SIG_IGN);

  g_devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  sigset_t ss;
  sigemptyset(&ss); sigaddset(&ss, SIGPIPE);
  if (posix_spawnattr_init(&g_spawn_attr) == 0) {
    posix_spawnattr_setsigdefault(&g_spawn_attr, &ss);
    posix_spawnattr_setflags(&g_spawn_attr, POSIX_SPAWN_SETSIGDEF);
    g_spawn_attr_init = true;
  }

  if (!log_path.empty() && (g_log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666)) < 0)
    die("cannot open log " + log_path);

  curl_global_init(CURL_GLOBAL_DEFAULT);
  CURL* h = curl_easy_init();
  curl_slist* hdr = curl_slist_append(nullptr, "Content-Type: application/json");
  hdr = curl_slist_append(hdr, "Expect:");
  if (!key.empty()) hdr = curl_slist_append(hdr, ("Authorization: Bearer " + key).c_str());
  string resp;
  curl_easy_setopt(h, CURLOPT_URL, url.c_str());
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
  curl_easy_setopt(h, CURLOPT_POST, 1L);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_data);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &resp);
  curl_easy_setopt(h, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 131072L);
  curl_easy_setopt(h, CURLOPT_UPLOAD_BUFFERSIZE, 524288L);
  curl_easy_setopt(h, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPIDLE, 30L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPINTVL, 15L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPCNT, 3L);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT, http_to);

  if (g_log_fd >= 0) {
    log_start("header");
    log_str("harness", "bare");
    log_num("version", 2);
    log_str("id", new_id());
    log_str("model", model);
    log_str("effort", send_effort ? effort : "none");
    log_num("promptSubmittedAtMs", now_ms());
    log_str("prompt", prompt);
    log_end();
  }

  // Single append-only request buffer: pre + msgs (+ temporary post during POST). No system message.
  string post = string("],\"tools\":") + TOOLS;
  if (send_effort) { post += ",\"reasoning_effort\":"; dump_string(effort, post); }
  post += '}';

  string body = "{\"model\":";
  dump_string(model, body);
  body += ",\"messages\":[{\"role\":\"user\",\"content\":";
  dump_string(prompt, body);
  body += '}';

  auto finish = [&](const char* status, string_view err) {
    if (g_log_fd < 0) return;
    log_start("end");
    log_str("status", status);
    log_num("endedAtMs", now_ms());
    if (!err.empty()) log_str("error", err);
    log_end();
    close(g_log_fd);
    g_log_fd = -1;
  };
  auto fail = [&](const string& err) -> void {
    fprintf(stderr, "bare: %s\n", err.c_str());
    finish("error", err);
    exit(1);
  };

  long steps = 0;
  for (;;) {
    if (max_steps && ++steps > max_steps) fail("step cap reached");
    size_t body_len = body.size();
    body += post;
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body.size());

    long http = 0;
    string cerr;
    long long t0 = steady_ms();
    CURLcode rc_last = CURLE_OK;
    for (int attempt = 0; attempt < 4; attempt++) {
      resp.clear();
      http = 0;
      CURLcode rc = rc_last = curl_easy_perform(h);
      if (rc == CURLE_OK) curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http);
      else cerr = curl_easy_strerror(rc);
      if (http == 200 || rc_last == CURLE_OPERATION_TIMEDOUT) break;
      if (http != 0 && http != 429 && http < 500) break;  // client error: retrying will not help
      if (attempt < 3) {
        curl_off_t ra = 0;
        if (rc_last == CURLE_OK) curl_easy_getinfo(h, CURLINFO_RETRY_AFTER, &ra);
        unsigned wait_s = (ra > 0) ? unsigned(std::min<curl_off_t>(ra, 60)) : (1u << attempt);
        sleep(wait_s);
      }
    }
    long long latency = steady_ms() - t0;
    body.resize(body_len);
    if (http != 200) fail("http " + std::to_string(http) + " " + cerr + ": " + resp.substr(0, 500));

    J r;
    string perr;
    if (!parse_json(resp, r, perr)) fail("bad response: " + perr);
    J* choices = r.get("choices");
    J* msg = choices && choices->t == J::Arr && !choices->a.empty() ? choices->a[0].get("message") : nullptr;
    if (!msg || msg->t != J::Obj) fail("no message in response: " + resp.substr(0, 500));

    // Send the whole assistant message back: every non-null field, role first, content always a string.
    J am = J::obj();
    am.o.reserve(msg->o.size() + 2);
    am.set("role", J::str("assistant"));
    J* content = msg->get("content");
    am.set("content", content && content->t == J::Str ? std::move(*content) : J::str(""));
    for (auto& [k, v] : msg->o) {
      if (k != "role" && k != "content" && v.t != J::Null && !(k == "tool_calls" && v.t == J::Arr && v.a.empty()))
        am.set(std::move(k), std::move(v));
    }
    const J* calls = am.get("tool_calls");
    bool has_calls = calls && calls->t == J::Arr && !calls->a.empty();

    size_t am_off = 0, am_len = 0;
    bool logging = g_log_fd >= 0;
    if (has_calls || logging) {
      body += ',';
      am_off = body.size();
      dump(am, body);
      am_len = body.size() - am_off;
    }

    if (logging) {
      log_start("assistant");
      log_num("atMs", now_ms());
      log_num("latencyMs", latency);
      log_str("model", r.view("model"));
      log_key("message");
      g_log_buf.append(body, am_off, am_len);
      if (const J* u = r.get("usage")) { log_key("usage"); dump(*u, g_log_buf); }
      log_end();
    }

    if (!has_calls) {
      if (choices->a[0].view("finish_reason") == "length") fail("reply cut off (finish_reason=length)");
      const string* ans_p = am.str_ptr("content");
      string_view answer = ans_p ? string_view(*ans_p) : string_view{};
      if (logging) {
        log_start("final");
        log_num("atMs", now_ms());
        log_str("text", answer);
        log_end();
      }
      fwrite(answer.data(), 1, answer.size(), stdout);
      fputc('\n', stdout);
      fflush(stdout);
      finish("ok", "");
      return 0;
    }

    // All tool calls of this turn run at once; results go back in the original order.
    size_t n = calls->a.size();
    std::vector<string> outs(n);
    std::vector<J> inputs(logging ? n : 0);
    std::vector<Job> jobs(n);
    long long t_run = steady_ms();
    for (size_t k = 0; k < n; k++) {
      const J& c = calls->a[k];
      const J* fn = c.get("function");
      string_view name = fn ? fn->view("name") : string_view{};
      string_view args = fn ? fn->view("arguments") : string_view{};
      J local_inp;
      J& inp = logging ? inputs[k] : local_inp;
      string ierr;
      bool ok = parse_json(args.empty() ? string_view("{}") : args, inp, ierr);
      if (!ok) outs[k] = "error: arguments are not valid JSON: " + ierr;
      if (name != "bash") outs[k] = "error: unknown tool " + string(name);
      else if (ok) {
        const string* cmd = inp.str_ptr("command");
        if (!cmd || cmd->empty()) outs[k] = "error: missing command";
        else {
          if (verbose) fprintf(stderr, "$ %s\n", cmd->c_str());
          start(jobs[k], cmd->c_str());
          if (seq) run_all(jobs, cmd_to * 1000);  // sequential: finish this call before the next
        }
      }
      if (!outs[k].empty()) jobs[k].exited = true;
    }
    run_all(jobs, cmd_to * 1000);
    long long dur = steady_ms() - t_run;
    for (size_t k = 0; k < n; k++) {
      if (outs[k].empty()) outs[k] = result(jobs[k], cmd_to);
      const J& c = calls->a[k];
      string_view id_v = c.view("id");
      body += ",{\"role\":\"tool\",\"tool_call_id\":";
      dump_string(id_v, body);
      body += ",\"content\":";
      size_t out_off = body.size();
      dump_string(outs[k], body);
      size_t out_len = body.size() - out_off;
      body += '}';
      if (logging) {
        const J* fn = c.get("function");
        log_start("tool");
        log_num("atMs", now_ms());
        log_str("toolCallId", id_v);
        log_str("name", fn ? fn->view("name") : string_view{});
        log_key("input");
        dump(inputs[k], g_log_buf);
        log_key("output");
        g_log_buf.append(body, out_off, out_len);
        log_num("durationMs", dur);
        log_end();
      }
    }
  }
}
