// mozc-ai-helper (Phase 1, method 1): scoring helper process.
//
// Protocol: JSON Lines on stdin/stdout (daemon <-> helper). All diagnostics
// go to stderr. The helper never writes payloads (context/candidates) to
// disk or to any log.
//
// Commands:
//   {"id":N,"cmd":"load","model":"<path.gguf>"}
//     -> {"id":N,"ok":true}
//   {"id":N,"cmd":"score","context":"...","candidates":["...","..."]}
//     -> {"id":N,"ok":true,"scores":[<mean logprob per candidate>]}
//   {"id":N,"cmd":"shutdown"} -> {"id":N,"ok":true} then exit 0
//
// Scoring is method C (Phase 0 decision): teacher forcing. The full text is
// context + candidate (direct concatenation: Japanese continuation has no
// separating space; Phase 0's llama-perplexity --multiple-choice inserted a
// space uniformly for all candidates, noted there as negligible). The score
// is the mean per-token logprob of the candidate tokens (acc_norm style,
// same as Phase 0 method C).
//
// On POSIX builds the helper sets PR_SET_PDEATHSIG=SIGTERM so a killed
// daemon takes the helper with it (VM-test analogue of the Windows Job
// Object JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, which the daemon applies on
// Windows -- see daemon/helper_platform_windows.go).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "llama.h"

#if defined(__linux__)
#include <csignal>
#include <sys/prctl.h>
#endif

namespace {

// ---------- minimal JSON extraction (flat objects, string arrays) ----------

void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp < 0x80) {
    *out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    *out += static_cast<char>(0xC0 | (cp >> 6));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    *out += static_cast<char>(0xE0 | (cp >> 12));
    *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    *out += static_cast<char>(0xF0 | (cp >> 18));
    *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// Parses a JSON string starting at s[pos]=='"'. Returns false on error.
bool ParseJsonString(const std::string& s, size_t* pos, std::string* out) {
  if (*pos >= s.size() || s[*pos] != '"') return false;
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    const char c = s[(*pos)++];
    if (c == '"') return true;
    if (c == '\\' && *pos < s.size()) {
      const char e = s[(*pos)++];
      switch (e) {
        case '"': *out += '"'; break;
        case '\\': *out += '\\'; break;
        case '/': *out += '/'; break;
        case 'n': *out += '\n'; break;
        case 'r': *out += '\r'; break;
        case 't': *out += '\t'; break;
        case 'b': *out += '\b'; break;
        case 'f': *out += '\f'; break;
        case 'u': {
          if (*pos + 4 > s.size()) return false;
          uint32_t cp = std::stoul(s.substr(*pos, 4), nullptr, 16);
          *pos += 4;
          if (cp >= 0xD800 && cp <= 0xDBFF && *pos + 6 <= s.size() &&
              s[*pos] == '\\' && s[*pos + 1] == 'u') {
            const uint32_t lo = std::stoul(s.substr(*pos + 2, 4), nullptr, 16);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              *pos += 6;
            }
          }
          AppendUtf8(out, cp);
          break;
        }
        default: return false;
      }
    } else {
      *out += c;
    }
  }
  return false;
}

// Finds "key" and parses the following string value.
bool GetStringField(const std::string& s, const std::string& key,
                    std::string* out) {
  const std::string pat = "\"" + key + "\"";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  p = s.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
  return ParseJsonString(s, &p, out);
}

bool GetIntField(const std::string& s, const std::string& key, int* out) {
  const std::string pat = "\"" + key + "\"";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  p = s.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
  try {
    *out = std::stoi(s.substr(p));
  } catch (...) {
    return false;
  }
  return true;
}

bool GetStringArrayField(const std::string& s, const std::string& key,
                         std::vector<std::string>* out) {
  const std::string pat = "\"" + key + "\"";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  p = s.find('[', p + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  out->clear();
  while (p < s.size()) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == ',' ||
                            s[p] == '\n' || s[p] == '\r')) {
      ++p;
    }
    if (p < s.size() && s[p] == ']') return true;
    std::string v;
    if (!ParseJsonString(s, &p, &v)) return false;
    out->push_back(v);
  }
  return false;
}

std::string JsonEscape(const std::string& s) {
  std::string out;
  for (const unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char tmp[8];
          std::snprintf(tmp, sizeof(tmp), "\\u%04x", c);
          out += tmp;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

void ReplyError(int id, const std::string& msg) {
  std::cout << "{\"id\":" << id << ",\"ok\":false,\"error\":\""
            << JsonEscape(msg) << "\"}" << std::endl;
}

// ---------- llama scoring ----------

struct Scorer {
  llama_model* model = nullptr;
  llama_context* ctx = nullptr;
  const llama_vocab* vocab = nullptr;

  bool Load(const std::string& path) {
    Unload();
    llama_model_params mp = llama_model_default_params();
    const char* gpu = std::getenv("HELPER_GPU_LAYERS");
    mp.n_gpu_layers = gpu != nullptr ? std::atoi(gpu) : 999;
    model = llama_model_load_from_file(path.c_str(), mp);
    if (model == nullptr) return false;
    llama_context_params cp = llama_context_default_params();
    cp.n_ctx = 512;
    cp.n_batch = 512;
    cp.n_ubatch = 512;
    ctx = llama_init_from_model(model, cp);
    if (ctx == nullptr) return false;
    vocab = llama_model_get_vocab(model);
    return true;
  }

  void Unload() {
    if (ctx != nullptr) llama_free(ctx);
    if (model != nullptr) llama_model_free(model);
    ctx = nullptr;
    model = nullptr;
    vocab = nullptr;
  }

  std::vector<llama_token> Tokenize(const std::string& text, bool add_bos) {
    const int n = -llama_tokenize(vocab, text.c_str(),
                                  static_cast<int32_t>(text.size()), nullptr,
                                  0, add_bos, /*special=*/true);
    std::vector<llama_token> toks(static_cast<size_t>(n));
    llama_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()),
                   toks.data(), n, add_bos, /*special=*/true);
    return toks;
  }

  // Mean per-token logprob of candidate tokens in context+candidate.
  bool Score(const std::string& context, const std::string& candidate,
             double* out) {
    std::vector<llama_token> ctx_toks = Tokenize(context, /*add_bos=*/true);
    std::vector<llama_token> cand_toks =
        Tokenize(candidate, /*add_bos=*/false);
    if (cand_toks.empty()) return false;
    std::vector<llama_token> all = ctx_toks;
    all.insert(all.end(), cand_toks.begin(), cand_toks.end());
    if (static_cast<int>(all.size()) > llama_n_ctx(ctx)) return false;

    llama_memory_clear(llama_get_memory(ctx), true);
    llama_batch batch = llama_batch_init(static_cast<int32_t>(all.size()), 0, 1);
    const size_t first_scored_pos = ctx_toks.size();  // token index
    for (size_t i = 0; i < all.size(); ++i) {
      batch.token[i] = all[i];
      batch.pos[i] = static_cast<llama_pos>(i);
      batch.n_seq_id[i] = 1;
      batch.seq_id[i][0] = 0;
      // Logits at position i score token i+1, so they are needed only
      // when i+1 is a candidate token AND exists. (Requesting logits for
      // the final position made the scoring loop read all[i+1] out of
      // bounds -- fixed.)
      batch.logits[i] =
          (i + 1 >= first_scored_pos && i + 1 < all.size()) ? 1 : 0;
    }
    batch.n_tokens = static_cast<int32_t>(all.size());
    if (llama_decode(ctx, batch) != 0) {
      llama_batch_free(batch);
      return false;
    }
    const int n_vocab = llama_vocab_n_tokens(vocab);
    double sum = 0.0;
    for (size_t i = 0; i < all.size(); ++i) {
      if (!batch.logits[i]) continue;
      // NOTE: in this llama.cpp version llama_get_logits_ith takes the
      // batch token index (translated via output_ids), NOT a sequential
      // output counter. Passing a counter returns nullptr for any batch
      // whose first tokens have no logits requested (fixed: this made
      // every score fail whenever the context was non-empty).
      const float* logits = llama_get_logits_ith(ctx, static_cast<int32_t>(i));
      if (logits == nullptr) {
        llama_batch_free(batch);
        return false;
      }
      // Token scored by logits at position i is all[i+1].
      const llama_token target = all[i + 1];
      double max_logit = logits[0];
      for (int v = 1; v < n_vocab; ++v) {
        if (logits[v] > max_logit) max_logit = logits[v];
      }
      double denom = 0.0;
      for (int v = 0; v < n_vocab; ++v) {
        denom += std::exp(static_cast<double>(logits[v]) - max_logit);
      }
      sum += (static_cast<double>(logits[target]) - max_logit) -
             std::log(denom);
    }
    llama_batch_free(batch);
    *out = sum / static_cast<double>(cand_toks.size());
    return true;
  }
};

void LogNull(ggml_log_level, const char*, void*) {}

}  // namespace

int main() {
#if defined(__linux__)
  prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
  llama_log_set(LogNull, nullptr);  // keep stdout protocol-only
  llama_backend_init();
  Scorer scorer;

  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    int id = 0;
    GetIntField(line, "id", &id);
    std::string cmd;
    if (!GetStringField(line, "cmd", &cmd)) continue;
    if (cmd == "load") {
      std::string model;
      if (!GetStringField(line, "model", &model) || model.empty()) {
        ReplyError(id, "missing model path");
        continue;
      }
      if (!scorer.Load(model)) {
        ReplyError(id, "model load failed");
        continue;
      }
      std::cout << "{\"id\":" << id << ",\"ok\":true}" << std::endl;
    } else if (cmd == "score") {
      if (scorer.model == nullptr) {
        ReplyError(id, "model not loaded");
        continue;
      }
      std::string context;
      GetStringField(line, "context", &context);
      std::vector<std::string> candidates;
      if (!GetStringArrayField(line, "candidates", &candidates)) {
        ReplyError(id, "bad candidates");
        continue;
      }
      std::string out = "{\"id\":" + std::to_string(id) + ",\"ok\":true,\"scores\":[";
      bool ok = true;
      for (size_t i = 0; i < candidates.size(); ++i) {
        double s = 0.0;
        if (!scorer.Score(context, candidates[i], &s)) {
          ok = false;
          break;
        }
        if (i) out += ",";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.6f", s);
        out += buf;
      }
      out += "]}";
      if (!ok) {
        ReplyError(id, "score failed");
      } else {
        std::cout << out << std::endl;
      }
    } else if (cmd == "shutdown") {
      std::cout << "{\"id\":" << id << ",\"ok\":true}" << std::endl;
      scorer.Unload();
      llama_backend_free();
      return 0;
    } else {
      ReplyError(id, "unknown cmd");
    }
  }
  scorer.Unload();
  llama_backend_free();
  return 0;
}
