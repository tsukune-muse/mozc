// See ai_pipe_client.h for the contract. No raw context/candidate string is
// ever written to disk or to any log by this file (plan slot 2 / fix point 5).
#include "rewriter/ai_pipe_client.h"

#include <algorithm>
#include <cstring>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#endif

namespace mozc {
namespace ai_daemon {
namespace {

#if defined(_WIN32)
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\mozc-ai-daemon-v1";
#else
std::string SocketPath() {
  if (const char* env = std::getenv("MOZC_AI_SOCKET")) return env;
  return "/tmp/mozc-ai-daemon.sock";
}
#endif

// Minimal connection abstraction with deadline-bounded connect/send/recv.
struct Conn {
#if defined(_WIN32)
  HANDLE h = INVALID_HANDLE_VALUE;
  bool Connect(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
      h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                      OPEN_EXISTING, 0, nullptr);
      if (h != INVALID_HANDLE_VALUE) return true;
      const DWORD err = GetLastError();
      if (err == ERROR_PIPE_BUSY &&
          std::chrono::steady_clock::now() < deadline) {
        WaitNamedPipeW(kPipeName, 5);
        continue;
      }
      return false;  // ERROR_FILE_NOT_FOUND etc.: daemon absent.
    }
  }
  bool SendAll(const std::string& data) {
    DWORD written_total = 0;
    while (written_total < data.size()) {
      DWORD written = 0;
      if (!WriteFile(h, data.data() + written_total,
                     static_cast<DWORD>(data.size() - written_total),
                     &written, nullptr)) {
        return false;
      }
      written_total += written;
    }
    return true;
  }
  // Byte-mode read of one '\n'-terminated line with an overall deadline,
  // implemented with overlapped I/O + WaitForSingleObject.
  bool RecvLine(int timeout_ms, std::string* out) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ov.hEvent == nullptr) return false;
    bool ok = false;
    char buf[4096];
    for (;;) {
      DWORD read = 0;
      ResetEvent(ov.hEvent);
      const BOOL started = ReadFile(h, buf, sizeof(buf), &read, &ov);
      if (!started && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) != WAIT_OBJECT_0) {
          CancelIo(h);
          break;
        }
        if (!GetOverlappedResult(h, &ov, &read, FALSE)) break;
      } else if (!started) {
        break;
      }
      if (read == 0) break;
      out->append(buf, read);
      if (out->find('\n') != std::string::npos) {
        ok = true;
        break;
      }
      // Overall budget is enforced by the caller-side single-shot timeout:
      // subsequent chunks reuse the same timeout value; the daemon replies
      // are a few hundred bytes so one chunk is the norm.
    }
    CloseHandle(ov.hEvent);
    if (!ok) return false;
    out->resize(out->find('\n'));
    return true;
  }
  ~Conn() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
#else
  int fd = -1;
  bool Connect(int timeout_ms) {
    fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string path = SocketPath();
    if (path.size() >= sizeof(addr.sun_path)) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno == EINPROGRESS) {
      pollfd pfd{fd, POLLOUT, 0};
      if (::poll(&pfd, 1, timeout_ms) <= 0) return false;
      int err = 0;
      socklen_t len = sizeof(err);
      if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
        return false;  // ENOENT/ECONNREFUSED: daemon absent.
      }
    } else if (rc < 0) {
      return false;
    }
    return true;  // stays nonblocking; Send/Recv poll on deadlines.
  }
  bool SendAll(const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
      pollfd pfd{fd, POLLOUT, 0};
      if (::poll(&pfd, 1, kIoTimeoutMs) <= 0) return false;
      const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }
  bool RecvLine(int timeout_ms, std::string* out) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
      const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
      pollfd pfd{fd, POLLIN, 0};
      if (::poll(&pfd, 1, static_cast<int>(remain)) <= 0) return false;
      const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) return false;
      out->append(buf, static_cast<size_t>(n));
      const size_t pos = out->find('\n');
      if (pos != std::string::npos) {
        out->resize(pos);
        return true;
      }
    }
    return false;
  }
  ~Conn() {
    if (fd >= 0) ::close(fd);
  }
#endif
};

}  // namespace

std::string JsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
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

std::string BuildScoreRequest(const std::string& context,
                              const std::vector<std::string>& candidates) {
  std::string out = "{\"type\":\"score\",\"context\":\"" + JsonEscape(context) +
                    "\",\"candidates\":[";
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (i) out += ",";
    out += "\"" + JsonEscape(candidates[i]) + "\"";
  }
  out += "]}";
  return out;
}

bool ParseOrderReply(const std::string& line, size_t n,
                     std::vector<int>* order) {
  const size_t lb = line.find('[');
  const size_t rb = line.rfind(']');
  if (lb == std::string::npos || rb == std::string::npos || rb <= lb) {
    return false;
  }
  std::vector<int> parsed;
  std::string num;
  for (size_t i = lb + 1; i <= rb; ++i) {
    const char c = i < rb ? line[i] : ',';
    if (c == ',' || c == ' ') {
      if (!num.empty()) {
        try {
          parsed.push_back(std::stoi(num));
        } catch (...) {
          return false;
        }
        num.clear();
      }
    } else if ((c >= '0' && c <= '9') || c == '-') {
      num += c;
    } else if (c != ' ') {
      return false;
    }
  }
  if (parsed.size() != n) return false;
  std::vector<int> sorted = parsed;
  std::sort(sorted.begin(), sorted.end());
  for (size_t i = 0; i < n; ++i) {
    if (sorted[i] != static_cast<int>(i)) return false;
  }
  *order = parsed;
  return true;
}

ScoreStatus PipeClient::Score(const std::string& context,
                              const std::vector<std::string>& candidates,
                              std::vector<int>* order) {
  if (candidates.size() < 2) return ScoreStatus::kProtocolError;
  if (InBackoff()) return ScoreStatus::kUnavailable;  // <1 ms, no syscall.
  Conn conn;
  if (!conn.Connect(kConnectTimeoutMs)) {
    ArmBackoff();  // daemon absent: subsequent calls return in <1 ms.
    return ScoreStatus::kUnavailable;
  }
  if (!conn.SendAll(BuildScoreRequest(context, candidates) + "\n")) {
    return ScoreStatus::kTimeout;
  }
  std::string line;
  if (!conn.RecvLine(kIoTimeoutMs, &line)) return ScoreStatus::kTimeout;
  if (!ParseOrderReply(line, candidates.size(), order)) {
    return ScoreStatus::kProtocolError;
  }
  return ScoreStatus::kOk;
}

void PipeClient::NotifyAsync(const std::string& json_line) {
  if (InBackoff()) return;
  std::thread([this, json_line] {
    Conn conn;
    if (!conn.Connect(kConnectTimeoutMs)) {
      ArmBackoff();
      return;
    }
    conn.SendAll(json_line + "\n");  // one-way: never waits for a reply.
  }).detach();
}

}  // namespace ai_daemon
}  // namespace mozc
