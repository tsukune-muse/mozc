// AI daemon pipe client for AiRewriter (Phase 1).
//
// Transport: Windows Named Pipe (production) / Unix domain socket (POSIX,
// used only for VM integration tests). Protocol: JSON Lines, one request per
// connection for Rewrite scoring; Finish notifications are one-way.
//
// Fail-open contract (phase1-plan.md slot 3, step 2):
//  - Total budget 150 ms = connect 15 ms + send/recv 125 ms + 10 ms slack.
//  - On a connect error (daemon absent, ERROR_FILE_NOT_FOUND etc.) the call
//    returns in <1 ms and a 2.5 s reconnect backoff is armed; while the
//    backoff is active no connection is attempted at all.
//  - Any other failure (timeout, malformed reply) also returns "no reorder".
// This file intentionally has no Mozc/absl dependencies so the exact same
// translation unit is exercised by the standalone VM test harness.
#ifndef MOZC_REWRITER_AI_PIPE_CLIENT_H_
#define MOZC_REWRITER_AI_PIPE_CLIENT_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace mozc {
namespace ai_daemon {

inline constexpr int kConnectTimeoutMs = 15;
inline constexpr int kIoTimeoutMs = 125;
inline constexpr int kTotalBudgetMs = 150;  // 15 + 125 + 10 ms slack.
inline constexpr int kBackoffMs = 2500;     // 2-3 s reconnect backoff.
inline constexpr size_t kMaxCandidates = 8;

enum class ScoreStatus {
  kOk,            // daemon replied with an order.
  kUnavailable,   // connect failed / backoff active (daemon absent).
  kTimeout,       // connected but reply did not arrive within budget.
  kProtocolError, // malformed reply.
};

// Thread-safe (Rewrite may be called from the server thread only, but the
// backoff state is atomic anyway).
class PipeClient {
 public:
  PipeClient() = default;
  PipeClient(const PipeClient&) = delete;
  PipeClient& operator=(const PipeClient&) = delete;

  // Sends {"type":"score","context":...,"candidates":[...]} and fills
  // *order with a permutation of [0, candidates.size()).
  // Never blocks longer than kTotalBudgetMs; on kUnavailable after a fresh
  // connect error it returns in <1 ms (single failed CreateFile/connect).
  ScoreStatus Score(const std::string& context,
                    const std::vector<std::string>& candidates,
                    std::vector<int>* order);

  // One-way asynchronous notification (Finish). Fire-and-forget: runs on a
  // detached thread, never blocks the caller, failures are ignored.
  void NotifyAsync(const std::string& json_line);

  bool InBackoff() const {
    return std::chrono::steady_clock::now() < backoff_until_.load();
  }
  // Test hook.
  void ResetBackoff() { backoff_until_.store(Clock::time_point{}); }

 private:
  using Clock = std::chrono::steady_clock;
  void ArmBackoff() {
    backoff_until_.store(Clock::now() +
                         std::chrono::milliseconds(kBackoffMs));
  }
  std::atomic<Clock::time_point> backoff_until_{Clock::time_point{}};
};

// Builds the score request JSON line (no trailing newline).
std::string BuildScoreRequest(const std::string& context,
                              const std::vector<std::string>& candidates);
// Parses {"order":[2,0,1]} into *order. Validates it is a permutation of
// [0, n). Returns false on any malformation.
bool ParseOrderReply(const std::string& line, size_t n,
                     std::vector<int>* order);
std::string JsonEscape(const std::string& s);

}  // namespace ai_daemon
}  // namespace mozc

#endif  // MOZC_REWRITER_AI_PIPE_CLIENT_H_
