#include "http/handler.hpp"

#include <charconv>

namespace kvx::http {
namespace {

constexpr size_t kMaxKey = 256;
constexpr uint64_t kMaxTtlSec = 10ull * 365 * 24 * 3600;

int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Percent-decodes `in` into `buf` only when it contains '%'; returns the key view.
bool decode_key(std::string_view in, std::string& buf, std::string_view& key) {
  if (in.find('%') == std::string_view::npos) { key = in; return true; }
  buf.clear();
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] != '%') { buf += in[i]; continue; }
    if (i + 2 >= in.size()) return false;  // need two hex digits after '%'
    int hi = hexval(in[i + 1]), lo = hexval(in[i + 2]);
    if (hi < 0 || lo < 0) return false;
    buf += static_cast<char>(hi * 16 + lo);
    i += 2;
  }
  key = buf;
  return true;
}

// Query string: only `ttl=<seconds>` (1..10 years) is understood; unknown parameters are ignored.
bool parse_ttl(std::string_view query, int64_t& ttl_ms) {
  ttl_ms = 0;
  while (!query.empty()) {
    size_t amp = query.find('&');
    std::string_view kv = query.substr(0, amp);
    query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
    if (!kv.starts_with("ttl=")) continue;
    kv.remove_prefix(4);
    uint64_t sec = 0;
    auto [p, ec] = std::from_chars(kv.data(), kv.data() + kv.size(), sec);
    if (ec != std::errc{} || p != kv.data() + kv.size() || sec == 0 || sec > kMaxTtlSec) return false;
    ttl_ms = static_cast<int64_t>(sec * 1000);
  }
  return true;
}

}  // namespace

Route route(const Request& rq, std::string& keybuf, KvCall& call, std::string& out) {
  const bool ka = rq.keep_alive;
  auto reply = [&](int status, std::string_view body = "") {
    append_response(out, status, body, ka);
    return Route::Local;
  };
  const size_t qpos = rq.target.find('?');
  std::string_view path = rq.target.substr(0, qpos);
  std::string_view query = qpos == std::string_view::npos ? std::string_view{} : rq.target.substr(qpos + 1);

  if (path == "/health") return rq.method == Method::Get ? reply(200, "ok\n") : reply(405);
  if (path == "/metrics") return rq.method == Method::Get ? Route::Metrics : reply(405);
  if (!path.starts_with("/kv/")) return reply(404, "not found\n");

  std::string_view key;
  if (!decode_key(path.substr(4), keybuf, key) || key.empty() || key.size() > kMaxKey) return reply(400, "bad key\n");
  call.key = key;
  switch (rq.method) {
    case Method::Get: call.op = Op::Get; return Route::Kv;
    case Method::Delete: call.op = Op::Del; return Route::Kv;
    case Method::Put:
      call.op = Op::Put;
      if (!parse_ttl(query, call.ttl_ms)) return reply(400, "bad ttl\n");
      return Route::Kv;
    default: return reply(405);
  }
}

Mutation execute(Store& store, const KvCall& call, std::string_view value, bool ka, int64_t now, bool read_only,
                 std::string& out) {
  if (read_only && call.op != Op::Get) {
    append_response(out, 503, "read-only: write-ahead log failed\n", ka);
    return {};
  }
  switch (call.op) {
    case Op::Get:
      if (std::string_view v; store.get(call.key, now, v)) append_response(out, 200, v, ka, "application/octet-stream");
      else append_response(out, 404, "not found\n", ka);
      return {};
    case Op::Put: {
      const int64_t expire = call.ttl_ms > 0 ? now + call.ttl_ms : 0;
      switch (store.put(call.key, value, call.ttl_ms, now)) {
        case PutResult::Created: append_response(out, 201, "", ka); return {Mutation::Put, expire};
        case PutResult::Replaced: append_response(out, 200, "", ka); return {Mutation::Put, expire};
        case PutResult::TooLarge: append_response(out, 413, "value exceeds memory limit\n", ka); return {};
        case PutResult::NoMemory: append_response(out, 503, "out of memory\n", ka); return {};
      }
      append_response(out, 500, "", ka);
      return {};
    }
    case Op::Del:
      if (store.del(call.key, now)) { append_response(out, 204, "", ka); return {Mutation::Del, 0}; }
      append_response(out, 404, "not found\n", ka);
      return {};
  }
  return {};
}

}  // namespace kvx::http
