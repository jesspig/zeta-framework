#include "zeta/framework/process.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>
#include <utility>

#include "zeta/runtime/json.hpp"

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace zeta::framework {

struct ProcessSupervisor::Child {
  std::string id;
  std::string runner_path;
#if defined(_WIN32)
  void* process_handle = nullptr;
  void* thread_handle = nullptr;
#else
  int pid = -1;
#endif
  std::FILE* writer = nullptr;
  std::FILE* reader = nullptr;
  std::thread reader_thread;
  std::mutex write_mu;
  std::mutex queue_mu;
  std::condition_variable queue_cv;
  std::deque<std::string> lines;
  bool eof = false;
  bool reaped = false;
  int exit_code = 0;
};

bool ProcessSupervisor::poll_exit(Child& child, int timeout_ms,
                                  int& exit_code) {
  if (child.reaped) {
    exit_code = child.exit_code;
    return true;
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (true) {
#if defined(_WIN32)
    const DWORD waited = WaitForSingleObject(
        static_cast<HANDLE>(child.process_handle), 10);
    if (waited == WAIT_OBJECT_0) {
      DWORD code = 0;
      GetExitCodeProcess(static_cast<HANDLE>(child.process_handle), &code);
      child.exit_code = static_cast<int>(code);
      child.reaped = true;
      exit_code = child.exit_code;
      return true;
    }
#else
    int status = 0;
    const pid_t result = ::waitpid(child.pid, &status, WNOHANG);
    if (result == child.pid) {
      if (WIFEXITED(status)) {
        child.exit_code = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        child.exit_code = 128 + WTERMSIG(status);
      } else {
        child.exit_code = -1;
      }
      child.reaped = true;
      exit_code = child.exit_code;
      return true;
    }
    if (result < 0) {
      child.exit_code = -1;
      child.reaped = true;
      exit_code = child.exit_code;
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
    if (std::chrono::steady_clock::now() >= deadline) return false;
  }
}

void ProcessSupervisor::terminate_child(Child& child) {
  int code = 0;
  if (poll_exit(child, 0, code)) return;
#if defined(_WIN32)
  TerminateProcess(static_cast<HANDLE>(child.process_handle), 1);
#else
  ::kill(static_cast<pid_t>(child.pid), SIGTERM);
  if (!poll_exit(child, 300, code)) {
    ::kill(static_cast<pid_t>(child.pid), SIGKILL);
  }
#endif
  poll_exit(child, 2000, code);
}

void ProcessSupervisor::close_handles(Child& child) {
  if (child.writer != nullptr) {
    std::fclose(child.writer);
    child.writer = nullptr;
  }
  if (child.reader_thread.joinable()) child.reader_thread.join();
  if (child.reader != nullptr) {
    std::fclose(child.reader);
    child.reader = nullptr;
  }
#if defined(_WIN32)
  if (child.thread_handle != nullptr) {
    CloseHandle(static_cast<HANDLE>(child.thread_handle));
    child.thread_handle = nullptr;
  }
  if (child.process_handle != nullptr) {
    CloseHandle(static_cast<HANDLE>(child.process_handle));
    child.process_handle = nullptr;
  }
#endif
}

void ProcessSupervisor::reader_loop(Child* child) {
  char buffer[8192];
  while (std::fgets(buffer, sizeof(buffer), child->reader) != nullptr) {
    std::string line(buffer);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
      line.pop_back();
    }
    {
      const std::lock_guard<std::mutex> lock(child->queue_mu);
      child->lines.push_back(std::move(line));
    }
    child->queue_cv.notify_all();
  }
  {
    const std::lock_guard<std::mutex> lock(child->queue_mu);
    child->eof = true;
  }
  child->queue_cv.notify_all();
}

ProcessSupervisor::RoundtripResult ProcessSupervisor::call_child(
    Child& child, const std::string& method, const Value& params,
    int timeout_ms) {
  RoundtripResult outcome;
  Value frame = Value::object({{"method", Value::string(method)},
                               {"params", params}});
  auto text = runtime::serialize_json(frame);
  if (!text.ok()) {
    outcome.error_message = "request frame serialization failed";
    return outcome;
  }
  {
    const std::lock_guard<std::mutex> lock(child.write_mu);
    if (child.writer == nullptr ||
        std::fputs(text.text->c_str(), child.writer) == EOF ||
        std::fputc('\n', child.writer) == EOF ||
        std::fflush(child.writer) != 0) {
      outcome.crashed = true;
      outcome.error_message = "write to child failed";
      poll_exit(child, 2000, outcome.exit_code);
      return outcome;
    }
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (true) {
    std::string line;
    {
      std::unique_lock<std::mutex> lock(child.queue_mu);
      const bool ready = child.queue_cv.wait_until(
          lock, deadline,
          [&] { return !child.lines.empty() || child.eof; });
      if (!ready && child.lines.empty() && !child.eof) {
        outcome.timed_out = true;
        outcome.error_message = "child request timed out";
        return outcome;
      }
      if (child.eof && child.lines.empty()) {
        outcome.crashed = true;
        outcome.error_message = "child process exited during request";
        poll_exit(child, 2000, outcome.exit_code);
        return outcome;
      }
      line = std::move(child.lines.front());
      child.lines.pop_front();
    }
    auto parsed = runtime::parse_json(line);
    if (!parsed.ok() || !parsed.value->is_object()) continue;
    if (const Value* error = parsed.value->find("error")) {
      outcome.error_message =
          error->is_string() ? *error->as_string() : "child returned an error";
      return outcome;
    }
    if (const Value* result = parsed.value->find("result")) {
      outcome.ok = true;
      outcome.result = *result;
      return outcome;
    }
  }
}

ProcessSupervisor::~ProcessSupervisor() {
  std::map<std::string, std::shared_ptr<Child>> remaining;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    remaining = std::move(children_);
    children_.clear();
  }
  for (auto& entry : remaining) {
    auto child = std::move(entry.second);
    if (child) {
      terminate_child(*child);
      close_handles(*child);
    }
  }
}

std::unique_ptr<ProcessSupervisor::Child> ProcessSupervisor::spawn_child(
    const std::string& id, const std::string& runner_path,
    std::string& error) {
  auto child = std::make_unique<Child>();
  child->id = id;
  child->runner_path = runner_path;
#if defined(_WIN32)
  SECURITY_ATTRIBUTES attrs{};
  attrs.nLength = sizeof(attrs);
  attrs.bInheritHandle = TRUE;
  HANDLE child_in_read = nullptr;
  HANDLE child_in_write = nullptr;
  HANDLE child_out_read = nullptr;
  HANDLE child_out_write = nullptr;
  if (!CreatePipe(&child_in_read, &child_in_write, &attrs, 0) ||
      !CreatePipe(&child_out_read, &child_out_write, &attrs, 0)) {
    error = "CreatePipe failed";
    return nullptr;
  }
  SetHandleInformation(child_in_write, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(child_out_read, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &attrs,
                           OPEN_EXISTING, 0, nullptr);
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = child_in_read;
  startup.hStdOutput = child_out_write;
  startup.hStdError = nul != nullptr ? nul : child_out_write;
  std::string command_line = "\"" + runner_path + "\"";
  PROCESS_INFORMATION info{};
  const BOOL created = CreateProcessA(nullptr, command_line.data(), nullptr,
                                      nullptr, TRUE, 0, nullptr, nullptr,
                                      &startup, &info);
  CloseHandle(child_in_read);
  CloseHandle(child_out_write);
  if (nul != nullptr) CloseHandle(nul);
  if (!created) {
    CloseHandle(child_in_write);
    CloseHandle(child_out_read);
    error = "CreateProcess failed for " + runner_path + " (GetLastError=" +
            std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
    return nullptr;
  }
  child->process_handle = info.hProcess;
  child->thread_handle = info.hThread;
  child->writer = _fdopen(_open_osfhandle(
                              reinterpret_cast<intptr_t>(child_in_write), 0),
                          "w");
  child->reader = _fdopen(_open_osfhandle(
                              reinterpret_cast<intptr_t>(child_out_read), 0),
                          "r");
#else
  int inpipe[2] = {-1, -1};
  int outpipe[2] = {-1, -1};
  if (::pipe(inpipe) != 0 || ::pipe(outpipe) != 0) {
    error = "pipe failed";
    return nullptr;
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(inpipe[0], STDIN_FILENO);
    ::dup2(outpipe[1], STDOUT_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) ::dup2(devnull, STDERR_FILENO);
    ::close(inpipe[0]);
    ::close(inpipe[1]);
    ::close(outpipe[0]);
    ::close(outpipe[1]);
    ::execl(runner_path.c_str(), runner_path.c_str(),
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
  if (pid < 0) {
    error = "fork failed";
    return nullptr;
  }
  child->pid = static_cast<int>(pid);
  ::close(inpipe[0]);
  ::close(outpipe[1]);
  child->writer = ::fdopen(inpipe[1], "w");
  child->reader = ::fdopen(outpipe[0], "r");
#endif
  if (child->writer == nullptr || child->reader == nullptr) {
    error = "stream setup failed for child";
    terminate_child(*child);
    if (child->reader != nullptr) {
      child->reader_thread = std::thread(reader_loop, child.get());
    }
    close_handles(*child);
    return nullptr;
  }
  std::setvbuf(child->writer, nullptr, _IONBF, 0);
  child->reader_thread = std::thread(reader_loop, child.get());
  return child;
}

void ProcessSupervisor::close_child(std::shared_ptr<Child> child) {
  if (!child) return;
  terminate_child(*child);
  close_handles(*child);
}

ProcessOutcome ProcessSupervisor::start(std::string id,
                                        std::string runner_path) {
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto existing = children_.find(id);
    if (existing != children_.end() && existing->second != nullptr) {
      int code = 0;
      if (!poll_exit(*existing->second, 0, code)) {
        ProcessOutcome outcome;
        outcome.ok = true;
        outcome.result = Value::string("already-running");
        return outcome;
      }
    }
  }
  std::string error;
  auto child = spawn_child(id, runner_path, error);
  ProcessOutcome outcome;
  if (!child) {
    const std::lock_guard<std::mutex> lock(mu_);
    ProcessRecord record;
    record.id = id;
    record.state = LoadState::Failed;
    record.detail = error;
    record.runner_path = runner_path;
    records_[id] = record;
    outcome.ok = false;
    outcome.error_code = "E-LOAD-02";
    outcome.message = error;
    return outcome;
  }
  auto handshake = call_child(*child, "ping", Value::object({}), 5000);
  if (!handshake.ok) {
    const std::string detail =
        handshake.crashed
            ? "child exited during handshake (code " +
                  std::to_string(handshake.exit_code) + ")"
            : handshake.error_message;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      ProcessRecord record;
      record.id = id;
      record.state = LoadState::Failed;
      record.detail = detail;
      record.runner_path = runner_path;
      if (handshake.crashed) record.exit_code = handshake.exit_code;
      records_[id] = record;
    }
    close_child(std::move(child));
    outcome.ok = false;
    outcome.error_code = "E-LOAD-02";
    outcome.message = detail;
    return outcome;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    ProcessRecord record;
    record.id = id;
    record.state = LoadState::Loaded;
    record.detail = "ready";
    record.runner_path = runner_path;
    records_[id] = record;
    children_[id] = std::move(child);
  }
  outcome.ok = true;
  outcome.result = handshake.result;
  return outcome;
}

ProcessOutcome ProcessSupervisor::request(const std::string& id,
                                          std::string method, Value params,
                                          int timeout_ms) {
  Child* child_ptr = nullptr;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto it = children_.find(id);
    if (it == children_.end() || it->second == nullptr) {
      ProcessOutcome outcome;
      outcome.ok = false;
      outcome.error_code = "E-LOAD-02";
      outcome.message = "no running child process: " + id;
      return outcome;
    }
    child_ptr = it->second.get();
  }
  auto response = call_child(*child_ptr, method, params, timeout_ms);
  ProcessOutcome outcome;
  if (response.ok) {
    outcome.ok = true;
    outcome.result = response.result;
    return outcome;
  }
  if (response.crashed) {
    const std::string detail = "child process exited code " +
                               std::to_string(response.exit_code) +
                               " during method '" + method + "'";
    std::shared_ptr<Child> dead;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      ProcessRecord& record = records_[id];
      record.state = LoadState::Failed;
      record.detail = detail;
      record.exit_code = response.exit_code;
      auto it = children_.find(id);
      if (it != children_.end()) {
        dead = std::move(it->second);
        children_.erase(it);
      }
    }
    if (dead) close_child(std::move(dead));
    outcome.ok = false;
    outcome.error_code = "E-LOAD-02";
    outcome.message = detail;
    return outcome;
  }
  if (response.timed_out) {
    const std::string detail = "child request timed out during method '" +
                               method + "'; child terminated";
    std::shared_ptr<Child> dead;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      ProcessRecord& record = records_[id];
      record.state = LoadState::Failed;
      record.detail = detail;
      auto it = children_.find(id);
      if (it != children_.end()) {
        dead = std::move(it->second);
        children_.erase(it);
      }
    }
    if (dead) close_child(std::move(dead));
    outcome.ok = false;
    outcome.error_code = "E-LOAD-02";
    outcome.message = detail;
    return outcome;
  }
  outcome.ok = false;
  outcome.error_code = "E-LOAD-02";
  outcome.message = response.error_message;
  return outcome;
}

bool ProcessSupervisor::stop(const std::string& id) {
  std::shared_ptr<Child> child;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto it = children_.find(id);
    if (it == children_.end()) return false;
    child = std::move(it->second);
    children_.erase(it);
  }
  int code = 0;
  if (!poll_exit(*child, 0, code)) {
    auto ignored = call_child(*child, "shutdown", Value::object({}), 1500);
    (void)ignored;
  }
  const bool exited = poll_exit(*child, 2000, code);
  close_child(std::move(child));
  {
    const std::lock_guard<std::mutex> lock(mu_);
    auto record_it = records_.find(id);
    if (record_it != records_.end() &&
        record_it->second.state == LoadState::Loaded) {
      record_it->second.state = LoadState::Discovered;
      record_it->second.detail = "stopped";
      record_it->second.exit_code = code;
    }
  }
  return exited;
}

bool ProcessSupervisor::is_running(const std::string& id) {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = children_.find(id);
  if (it == children_.end() || it->second == nullptr) return false;
  int code = 0;
  return !poll_exit(*it->second, 0, code);
}

std::optional<ProcessRecord> ProcessSupervisor::record(
    const std::string& id) const {
  const std::lock_guard<std::mutex> lock(mu_);
  auto it = records_.find(id);
  if (it == records_.end()) return std::nullopt;
  return it->second;
}

std::vector<ProcessRecord> ProcessSupervisor::records() const {
  const std::lock_guard<std::mutex> lock(mu_);
  std::vector<ProcessRecord> out;
  out.reserve(records_.size());
  for (const auto& kv : records_) out.push_back(kv.second);
  return out;
}

}  // namespace zeta::framework