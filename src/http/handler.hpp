#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "http/http.hpp"
#include "store/store.hpp"

namespace kvx::http {

enum class Op : uint8_t { Get, Put, Del };

// A validated key-value request, ready to run on the shard that owns the key.
struct KvCall {
  Op op = Op::Get;
  int64_t ttl_ms = 0;  // Put only; 0 = no expiry
  std::string_view key;
};

enum class Route { Local, Kv, Metrics };

// I/O-thread side. Local: the complete response was appended to `out`. Kv: `call` is filled
// (call.key points into `keybuf` or into req.target, so both must outlive the call).
// Metrics: the caller renders the page (it needs data from every thread).
Route route(const Request& req, std::string& keybuf, KvCall& call, std::string& out);

// Shard-thread side: run the call against the shard's store, append the response to `out`.
void execute(Store& store, const KvCall& call, std::string_view value, bool keep_alive, int64_t now_ms,
             std::string& out);

}  // namespace kvx::http
