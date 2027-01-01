#include "rewriter/ai_rewriter.h"

#include <algorithm>
#include <string>
#include <vector>

#include "converter/candidate.h"

namespace mozc {
namespace {

// Concatenated committed text from history segments = the context. Note
// (plan step 2): surrounding_text is often unavailable depending on the app;
// history segments are the reliable in-server source, so context is built
// from them only.
std::string BuildContext(const Segments& segments) {
  std::string context;
  for (const Segment& seg : segments.history_segments()) {
    if (seg.candidates_size() > 0) context += seg.candidate(0).value;
  }
  return context;
}

}  // namespace

AiRewriter::AiRewriter()
    : client_(std::make_unique<ai_daemon::PipeClient>()) {}

bool AiRewriter::Rewrite(const ConversionRequest& /*request*/,
                         Segments* segments) const {
  if (segments == nullptr) return false;
  const std::string context = BuildContext(*segments);
  bool updated = false;
  for (Segment& segment : segments->conversion_segments()) {
    const size_t n =
        std::min(segment.candidates_size(), ai_daemon::kMaxCandidates);
    if (n < 2) continue;
    std::vector<std::string> candidates;
    candidates.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      candidates.push_back(segment.candidate(i).value);
    }
    std::vector<int> order;
    if (client_->Score(context, candidates, &order) !=
        ai_daemon::ScoreStatus::kOk) {
      continue;  // Fail-open: keep the original order for every segment.
    }
    // Apply the permutation with move_candidate: walk target positions and
    // pull the wanted candidate into place.
    std::vector<int> current(n);
    for (size_t i = 0; i < n; ++i) current[i] = static_cast<int>(i);
    for (size_t pos = 0; pos < n; ++pos) {
      if (current[pos] == order[pos]) continue;
      size_t from = pos + 1;
      while (from < n && current[from] != order[pos]) ++from;
      if (from >= n) break;  // Should not happen (validated permutation).
      segment.move_candidate(static_cast<int>(from), static_cast<int>(pos));
      const int v = current[from];
      current.erase(current.begin() + from);
      current.insert(current.begin() + pos, v);
      updated = true;
    }
  }
  return updated;
}

void AiRewriter::Finish(const ConversionRequest& /*request*/,
                        const Segments& segments) {
  // One notification per committed segment. Payload carries only what the
  // daemon needs for structured statistics (it hashes readings/surfaces
  // before persisting; raw strings never reach disk -- plan fix point 5).
  for (const Segment& seg : segments.conversion_segments()) {
    if (seg.candidates_size() == 0) continue;
    const converter::Candidate& chosen = seg.candidate(0);
    std::string json = "{\"type\":\"finish\",\"key\":\"" +
                       ai_daemon::JsonEscape(chosen.key) +
                       "\",\"value\":\"" +
                       ai_daemon::JsonEscape(chosen.value) + "\"";
    if (!last_committed_key_.empty()) {
      json += ",\"prev_key\":\"" + ai_daemon::JsonEscape(last_committed_key_) +
              "\",\"prev_value\":\"" +
              ai_daemon::JsonEscape(last_committed_value_) + "\"";
    }
    json += "}";
    client_->NotifyAsync(json);  // Async one-way; failure ignored, no delay.
    last_committed_key_ = chosen.key;
    last_committed_value_ = chosen.value;
  }
}

}  // namespace mozc
