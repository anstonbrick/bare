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
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern char** environ;
using std::string;

// ---------- JSON ----------

struct J {
  enum T { Null, Bool, Num, Str, Arr, Obj } t = Null;
  bool b = false;
  string s;                             // Str: text. Num: the number as written.
  std::vector<J> a;                     // Arr
  std::vector<std::pair<string, J>> o;  // Obj, insertion order

  static J boolean(bool v) { J j; j.t = Bool; j.b = v; return j; }
  static J num(long long v) { J j; j.t = Num; j.s = std::to_string(v); return j; }
  static J str(string v) { J j; j.t = Str; j.s = std::move(v); return j; }
  static J arr() { J j; j.t = Arr; return j; }
  static J obj() { J j; j.t = Obj; return j; }
  J& set(const string& k, J v) { o.emplace_back(k, std::move(v)); return *this; }
  J& push(J v) { a.push_back(std::move(v)); return *this; }
  const J* get(const string& k) const {
    for (auto& [key, v] : o) if (key == k) return &v;
    return nullptr;
  }
  string text(const string& k) const {
    const J* v = get(k);
    return v && v->t == Str ? v->s : "";
  }
};

static void put_utf8(string& out, unsigned cp) {
  if (cp < 0x80) out += char(cp);
  else if (cp < 0x800) { out += char(0xC0 | cp >> 6); out += char(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) { out += char(0xE0 | cp >> 12); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
  else { out += char(0xF0 | cp >> 18); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
}

struct Parser {
  const string& p;
  size_t i = 0;
  explicit Parser(const string& s) : p(s) {}
  [[noreturn]] void fail(const char* m) { throw std::runtime_error(string("json: ") + m + " at " + std::to_string(i)); }
  char peek() { return i < p.size() ? p[i] : '\0'; }
  void ws() { while (i < p.size() && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) i++; }
  unsigned hex4() {
    if (i + 4 > p.size()) fail("short \\u");
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
      char c = p[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else fail("bad hex");
    }
    return v;
  }
  string string_() {
    string out;
    i++;  // opening quote
    for (;;) {
      if (i >= p.size()) fail("unterminated string");
      size_t run = i;  // copy plain runs in one go
      while (i < p.size() && p[i] != '"' && p[i] != '\\') i++;
      out.append(p, run, i - run);
      if (i >= p.size()) fail("unterminated string");
      if (p[i++] == '"') return out;
      if (i >= p.size()) fail("bad escape");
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
          unsigned cp = hex4();
          if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < p.size() && p[i] == '\\' && p[i + 1] == 'u') {
            size_t save = i;
            i += 2;
            unsigned lo = hex4();
            if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            else i = save;
          }
          put_utf8(out, cp);
          break;
        }
        default: fail("bad escape");
      }
    }
  }
  J value() {
    ws();
    if (i >= p.size()) fail("unexpected end");
    char c = p[i];
    if (c == '{') {
      J j = J::obj();
      i++; ws();
      if (peek() == '}') { i++; return j; }
      for (;;) {
        ws();
        if (peek() != '"') fail("expected key");
        string k = string_();
        ws();
        if (peek() != ':') fail("expected :");
        i++;
        j.set(k, value());
        ws();
        if (peek() == ',') { i++; continue; }
        if (peek() == '}') { i++; return j; }
        fail("expected , or }");
      }
    }
    if (c == '[') {
      J j = J::arr();
      i++; ws();
      if (peek() == ']') { i++; return j; }
      for (;;) {
        j.push(value());
        ws();
        if (peek() == ',') { i++; continue; }
        if (peek() == ']') { i++; return j; }
        fail("expected , or ]");
      }
    }
    if (c == '"') return J::str(string_());
    if (p.compare(i, 4, "true") == 0) { i += 4; return J::boolean(true); }
    if (p.compare(i, 5, "false") == 0) { i += 5; return J::boolean(false); }
    if (p.compare(i, 4, "null") == 0) { i += 4; return J{}; }
    size_t st = i;
    while (i < p.size() && (strchr("+-.eE", p[i]) || (p[i] >= '0' && p[i] <= '9'))) i++;
    if (st == i) fail("unexpected character");
    J j; j.t = J::Num; j.s = p.substr(st, i - st);
    return j;
  }
};

static J parse_json(const string& s) {
  Parser ps(s);
  J j = ps.value();
  ps.ws();
  if (ps.i != s.size()) ps.fail("trailing data");
  return j;
}

// Appends s as a JSON string. Bytes that are not valid UTF-8 become U+FFFD so the body is always valid JSON.
static void dump_string(const string& s, string& out) {
  out += '"';
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    if (c >= 0x20 && c < 0x80 && c != '"' && c != '\\') {  // plain ASCII run
      size_t st = i;
      while (i < s.size()) {
        unsigned char d = s[i];
        if (d < 0x20 || d >= 0x80 || d == '"' || d == '\\') break;
        i++;
      }
      out.append(s, st, i - st);
    } else if (c == '"') { out += "\\\""; i++; }
    else if (c == '\\') { out += "\\\\"; i++; }
    else if (c == '\n') { out += "\\n"; i++; }
    else if (c == '\r') { out += "\\r"; i++; }
    else if (c == '\t') { out += "\\t"; i++; }
    else if (c < 0x20) { char buf[8]; snprintf(buf, sizeof buf, "\\u%04x", c); out += buf; i++; }
    else {
      int n = 0;
      unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte (rejects overlong forms and surrogates)
      if (c >= 0xC2 && c <= 0xDF) n = 2;
      else if (c >= 0xE0 && c <= 0xEF) { n = 3; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
      else if (c >= 0xF0 && c <= 0xF4) { n = 4; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
      bool ok = n && i + n <= s.size();
      if (ok) { unsigned char b1 = s[i + 1]; ok = b1 >= lo && b1 <= hi; }
      for (int k = 2; ok && k < n; k++) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
      if (ok) { out.append(s, i, n); i += n; }
      else { out += "\xEF\xBF\xBD"; i++; }
    }
  }
  out += '"';
}

static string quote(const string& s) { string o; dump_string(s, o); return o; }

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

static string to_json(const J& j) { string s; dump(j, s); return s; }

// ---------- config ----------

// KEY=VALUE lines from ~/.config/bare/config and ~/.config/bare/env. BARE_<KEY> in the environment wins.
static std::map<string, string> g_conf;

static string trim(string s) {
  size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
  return a == string::npos ? "" : s.substr(a, b - a + 1);
}

static void load_file(const string& path) {
  FILE* f = fopen(path.c_str(), "r");
  if (!f) return;
  char line[16384];
  while (fgets(line, sizeof line, f)) {
    string l = trim(line);
    if (l.empty() || l[0] == '#') continue;
    if (l.compare(0, 7, "export ") == 0) l = trim(l.substr(7));
    size_t eq = l.find('=');
    if (eq == string::npos) continue;
    string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
    for (auto& ch : k) ch = char(toupper((unsigned char)ch));
    if (k.compare(0, 5, "BARE_") == 0) k = k.substr(5);
    if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0]) v = v.substr(1, v.size() - 2);
    g_conf[k] = v;
  }
  fclose(f);
}

static string cfg(const string& k) {
  if (const char* v = getenv(("BARE_" + k).c_str())) return v;
  auto it = g_conf.find(k);
  return it == g_conf.end() ? "" : it->second;
}

// ---------- tool execution ----------

static long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

struct Job {
  pid_t pid = -1;
  int out = -1, pidfd = -1;
  bool exited = false, timed_out = false;
  string head, tail;
  size_t total = 0;
  int code = 0;
};

static const size_t KEEP = 15000;  // output kept from each end of a long result

static void collect(Job& j, const char* b, size_t n) {
  j.total += n;
  if (j.head.size() < KEEP) {
    size_t k = std::min(n, KEEP - j.head.size());
    j.head.append(b, k);
    b += k; n -= k;
  }
  if (n) {
    j.tail.append(b, n);
    if (j.tail.size() > 2 * KEEP) j.tail.erase(0, j.tail.size() - KEEP);
  }
}

static void start(Job& j, const string& cmd) {
  int p[2];
  if (pipe2(p, O_CLOEXEC)) { j.exited = true; j.code = 127; return; }
  fcntl(p[0], F_SETFL, O_NONBLOCK);  // read end only: the child's write end stays blocking
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, p[1], 1);
  posix_spawn_file_actions_adddup2(&fa, p[1], 2);
  char* av[] = {const_cast<char*>("sh"), const_cast<char*>("-c"), const_cast<char*>(cmd.c_str()), nullptr};
  posix_spawnattr_t at;  // SIG_IGN would survive exec: give commands the default SIGPIPE so `cmd | head` ends
  sigset_t ss;
  sigemptyset(&ss); sigaddset(&ss, SIGPIPE);
  posix_spawnattr_init(&at); posix_spawnattr_setsigdefault(&at, &ss); posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
  int rc = posix_spawn(&j.pid, "/bin/sh", &fa, &at, av, environ);
  posix_spawnattr_destroy(&at);
  posix_spawn_file_actions_destroy(&fa);
  close(p[1]);
  if (rc) { close(p[0]); j.exited = true; j.code = 127; return; }
  j.out = p[0];
  j.pidfd = int(syscall(SYS_pidfd_open, j.pid, 0));
}

static void drain(Job& j) {
  char buf[65536];
  while (j.out >= 0) {
    ssize_t n = read(j.out, buf, sizeof buf);
    if (n > 0) { collect(j, buf, size_t(n)); continue; }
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
  drain(j);
  if (j.out >= 0) {  // a background process still holds the pipe: keep it open and discard its output
    fcntl(j.out, F_SETFL, 0);
    std::thread([fd = j.out] { char b[65536]; while (read(fd, b, sizeof b) > 0); close(fd); }).detach();
    j.out = -1;
  }
  if (j.pidfd >= 0) { close(j.pidfd); j.pidfd = -1; }
}

// Runs every job to completion at once. A job is done when its shell exits, even if a background
// process still holds the pipe open. Jobs still running after limit_ms (0 = no limit) are killed.
static void run_all(std::vector<Job>& jobs, long long limit_ms) {
  long long deadline = now_ms() + limit_ms;
  for (;;) {
    std::vector<pollfd> fds;
    std::vector<std::pair<Job*, bool>> who;  // (job, is_pidfd)
    for (auto& j : jobs) {
      if (j.exited || j.pid < 0) continue;  // not started yet
      if (j.out >= 0) { fds.push_back({j.out, POLLIN, 0}); who.push_back({&j, false}); }
      if (j.pidfd >= 0) { fds.push_back({j.pidfd, POLLIN, 0}); who.push_back({&j, true}); }
      else if (j.out < 0) reap(j);  // no pidfd and the pipe closed: the shell is on its way out
    }
    if (fds.empty()) return;
    int r = poll(fds.data(), fds.size(), limit_ms ? int(std::max(0LL, deadline - now_ms())) : -1);
    if (r < 0) { if (errno == EINTR) continue; return; }
    if (r == 0) {  // deadline passed
      for (auto& j : jobs) if (!j.exited && j.pid > 0) { kill(j.pid, SIGKILL); j.timed_out = true; reap(j); }
      continue;
    }
    for (size_t k = 0; k < fds.size(); k++) {
      if (!fds[k].revents) continue;
      Job& j = *who[k].first;
      if (j.exited) continue;
      if (who[k].second) reap(j);
      else {
        drain(j);
        if (j.out < 0 && j.pidfd < 0) reap(j);
      }
    }
  }
}

static string result(Job& j, long long timeout_s) {
  string out = j.head;
  if (j.tail.size() > KEEP) j.tail.erase(0, j.tail.size() - KEEP);
  size_t dropped = j.total - j.head.size() - j.tail.size();
  if (dropped) out += "\n[... " + std::to_string(dropped) + " bytes omitted ...]\n";
  out += j.tail;
  if (j.timed_out) out += "\n[timed out after " + std::to_string(timeout_s) + "s]";
  out += "\n[exit " + std::to_string(j.code) + "]";
  return out;
}

// ---------- HTTP ----------

static size_t on_data(char* p, size_t s, size_t n, void* u) {
  static_cast<string*>(u)->append(p, s * n);
  return s * n;
}

// ---------- main ----------

static FILE* g_log = nullptr;
static void log_line(const J& j) {
  if (!g_log) return;
  string s = to_json(j);
  s += '\n';
  fwrite(s.data(), 1, s.size(), g_log);
  fflush(g_log);
}

static string new_id() {  // random UUID (v4)
  unsigned char b[16] = {0};
  if (getrandom(b, 16, 0) != 16) memset(b, 0, 16);
  b[6] = (b[6] & 0x0F) | 0x40; b[8] = (b[8] & 0x3F) | 0x80;
  char out[40];
  snprintf(out, sizeof out, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return out;
}

static const char* TOOLS =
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
  string log_path = cfg("LOG"), verbose = cfg("VERBOSE");
  auto num = [](const char* k, long d) { string s = cfg(k); return s.empty() ? d : atol(s.c_str()); };
  long cmd_to = num("CMD_TIMEOUT", 0), http_to = num("HTTP_TIMEOUT", 0), max_steps = num("MAX_STEPS", 0);
  bool seq = cfg("PARALLEL") == "0";
  // Keep the key (and the rest of bare's settings) out of the environment the model's commands inherit.
  std::vector<string> drop;
  for (char** e = environ; *e; e++) if (!strncmp(*e, "BARE_", 5)) drop.push_back(string(*e, strcspn(*e, "=")));
  for (auto& k : drop) unsetenv(k.c_str());

  if (base.empty() || model.empty()) die("set BASE_URL and MODEL in " + dir + "/config (see README)");
  while (!base.empty() && base.back() == '/') base.pop_back();
  string url = base + "/chat/completions";
  bool send_effort = !effort.empty() && effort != "none";
  signal(SIGPIPE, SIG_IGN);

  if (!log_path.empty() && !(g_log = fopen(log_path.c_str(), "w"))) die("cannot open log " + log_path);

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
  curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT, http_to);

  long long t_start = now_ms();
  log_line(J::obj().set("type", J::str("header")).set("harness", J::str("bare")).set("version", J::num(2)).set("id", J::str(new_id()))
               .set("model", J::str(model)).set("effort", J::str(send_effort ? effort : "none"))
               .set("promptSubmittedAtMs", J::num(t_start)).set("prompt", J::str(prompt)));

  // The request body is built once and appended to. No system message: the conversation starts with the prompt.
  string pre = "{\"model\":" + quote(model) + ",\"messages\":[";
  string post = string("],\"tools\":") + TOOLS + (send_effort ? ",\"reasoning_effort\":" + quote(effort) : "") + "}";
  string msgs = "{\"role\":\"user\",\"content\":" + quote(prompt) + "}";
  string body;

  auto finish = [&](const char* status, const string& err) {
    J e = J::obj().set("type", J::str("end")).set("status", J::str(status)).set("endedAtMs", J::num(now_ms()));
    if (!err.empty()) e.set("error", J::str(err));
    log_line(e);
    if (g_log) fclose(g_log);
  };
  auto fail = [&](const string& err) -> void {
    fprintf(stderr, "bare: %s\n", err.c_str());
    finish("error", err);
    exit(1);
  };

  long steps = 0;
  for (;;) {
    if (max_steps && ++steps > max_steps) fail("step cap reached");
    body.clear();
    body.reserve(pre.size() + msgs.size() + post.size());
    body += pre; body += msgs; body += post;
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body.size());

    long http = 0;
    string cerr;
    long long t0 = now_ms();
    CURLcode rc_last = CURLE_OK;
    for (int attempt = 0; attempt < 4; attempt++) {
      resp.clear();
      http = 0;
      CURLcode rc = rc_last = curl_easy_perform(h);
      if (rc == CURLE_OK) curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http);
      else cerr = curl_easy_strerror(rc);
      if (http == 200 || rc_last == CURLE_OPERATION_TIMEDOUT) break;
      if (http != 0 && http != 429 && http < 500) break;  // client error: retrying will not help
      if (attempt < 3) sleep(1 << attempt);
    }
    long long latency = now_ms() - t0;
    if (http != 200) fail("http " + std::to_string(http) + " " + cerr + ": " + resp.substr(0, 500));

    J r;
    try { r = parse_json(resp); } catch (std::exception& e) { fail(string("bad response: ") + e.what()); }
    const J* choices = r.get("choices");
    const J* msg = choices && choices->t == J::Arr && !choices->a.empty() ? choices->a[0].get("message") : nullptr;
    if (!msg) fail("no message in response: " + resp.substr(0, 500));

    // Send the whole assistant message back: every non-null field, role first, content always a string.
    J am = J::obj().set("role", J::str("assistant"));
    const J* content = msg->get("content");
    am.set("content", content && content->t == J::Str ? *content : J::str(""));
    for (auto& [k, v] : msg->o)
      if (k != "role" && k != "content" && v.t != J::Null && !(k == "tool_calls" && v.a.empty())) am.set(k, v);
    const J* calls = msg->get("tool_calls");
    bool has_calls = calls && calls->t == J::Arr && !calls->a.empty();
    msgs += ','; dump(am, msgs);

    J lg = J::obj().set("type", J::str("assistant")).set("atMs", J::num(now_ms())).set("latencyMs", J::num(latency))
               .set("model", J::str(r.text("model"))).set("message", am);
    if (const J* u = r.get("usage")) lg.set("usage", *u);
    log_line(lg);

    if (!has_calls) {
      if (choices->a[0].text("finish_reason") == "length") fail("reply cut off (finish_reason=length)");
      string answer = content && content->t == J::Str ? content->s : "";
      log_line(J::obj().set("type", J::str("final")).set("atMs", J::num(now_ms())).set("text", J::str(answer)));
      fwrite(answer.data(), 1, answer.size(), stdout);
      fputc('\n', stdout);
      fflush(stdout);
      finish("ok", "");
      return 0;
    }

    // All tool calls of this turn run at once; results go back in the original order.
    size_t n = calls->a.size();
    std::vector<string> ids(n), names(n), outs(n);
    std::vector<J> inputs(n);
    std::vector<Job> jobs(n);
    long long t_run = now_ms();
    for (size_t k = 0; k < n; k++) {
      const J& c = calls->a[k];
      ids[k] = c.text("id");
      const J* fn = c.get("function");
      names[k] = fn ? fn->text("name") : "";
      string args = fn ? fn->text("arguments") : "";
      string command;
      bool ok = false;
      try {
        inputs[k] = parse_json(args.empty() ? "{}" : args);
        command = inputs[k].text("command");
        ok = true;
      } catch (std::exception& e) { outs[k] = string("error: arguments are not valid JSON: ") + e.what(); }
      if (names[k] != "bash") outs[k] = "error: unknown tool " + names[k];
      else if (ok && command.empty()) outs[k] = "error: missing command";
      else if (ok) {
        if (!verbose.empty() && verbose != "0") fprintf(stderr, "$ %s\n", command.c_str());
        start(jobs[k], command);
        if (seq) run_all(jobs, cmd_to * 1000);  // sequential: finish this call before the next
      } else jobs[k].exited = true;
      if (!outs[k].empty()) jobs[k].exited = true;
    }
    run_all(jobs, cmd_to * 1000);
    long long dur = now_ms() - t_run;
    for (size_t k = 0; k < n; k++) {
      if (outs[k].empty()) outs[k] = result(jobs[k], cmd_to);
      msgs += ",{\"role\":\"tool\",\"tool_call_id\":" + quote(ids[k]) + ",\"content\":" + quote(outs[k]) + "}";
      log_line(J::obj().set("type", J::str("tool")).set("atMs", J::num(now_ms())).set("toolCallId", J::str(ids[k]))
                   .set("name", J::str(names[k])).set("input", inputs[k]).set("output", J::str(outs[k])).set("durationMs", J::num(dur)));
    }
  }
}
