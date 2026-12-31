// AiRewriter (Phase 1): asks the local AI daemon (Named Pipe) to reorder the
// top candidates of each conversion segment. Reordering only -- it never
// commits anything (plan slot 2). Every failure path is fail-open: the
// original Mozc order is returned untouched.
//
// Rewrite(): synchronous scoring, total budget 150 ms (see ai_pipe_client.h).
// Finish():  one-way asynchronous notification so the daemon can record the
//            actually-committed surface form and detect retype pairs via the
//            next conversion's history (fix point 2). Never blocks.
#ifndef MOZC_REWRITER_AI_REWRITER_H_
#define MOZC_REWRITER_AI_REWRITER_H_

#include <memory>
#include <string>

#include "converter/segments.h"
#include "request/conversion_request.h"
#include "rewriter/ai_pipe_client.h"
#include "rewriter/rewriter_interface.h"

namespace mozc {

class AiRewriter : public RewriterInterface {
 public:
  AiRewriter();
  ~AiRewriter() override = default;
  AiRewriter(const AiRewriter&) = delete;
  AiRewriter& operator=(const AiRewriter&) = delete;

  int capability(const ConversionRequest& request) const override {
    return CONVERSION;
  }
  bool Rewrite(const ConversionRequest& request,
               Segments* segments) const override;
  void Finish(const ConversionRequest& request,
              const Segments& segments) override;

 private:
  // PipeClient is internally synchronized for the backoff state; Score is
  // called only from Rewrite (server thread).
  mutable std::unique_ptr<ai_daemon::PipeClient> client_;
  // Last committed (key, value) pair, kept in memory only, sent with the next
  // Finish notification so the daemon can detect a retype of the same reading
  // with a different surface form. Never persisted on this side.
  mutable std::string last_committed_key_;
  mutable std::string last_committed_value_;
};

}  // namespace mozc

#endif  // MOZC_REWRITER_AI_REWRITER_H_
