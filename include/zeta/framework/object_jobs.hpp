#pragma once
#include <mutex>
#include <thread>

#include "zeta/framework/store.hpp"
namespace zeta::framework::objects {
struct JobContext {
  std::string key;
  std::uint64_t generation, attempt;
};
struct JobRecord {
  std::string key, idempotency_key;
  Value payload;
  std::string status = "queued";
  std::uint64_t attempts = 0;
  std::optional<Value> result{};
  std::exception_ptr error{};
};
using JobHandler = std::function<Value(const Value&, JobContext)>;
class JobRunner {
 public:
  explicit JobRunner(JobHandler, std::uint64_t generation = 0,
                     std::uint64_t max_attempts = 3);
  std::shared_ptr<const JobRecord> enqueue(std::string, Value);
  void run();
  std::optional<JobRecord> record(const std::string&) const;
  std::optional<std::string> status(const std::string&) const;
  std::size_t active() const;
  std::size_t pending() const;
  void crash();
  void close();

 private:
  mutable std::mutex mutex_;
  bool closed_ = false;
  JobHandler handler_;
  std::uint64_t generation_, max_attempts_;
  std::size_t running_ = 0;
  std::vector<std::string> order_;
  std::map<std::string, std::shared_ptr<JobRecord>> records_;
};
class Watch {
 public:
  using Compute = std::function<Value()>;
  using Notify = std::function<void(Value, std::uint64_t)>;
  Watch(Store&, std::vector<DocumentHandle>, Compute, Notify, bool deduplicate);
  void stop();
  Value value() const;
  std::uint64_t version() const;

 private:
  struct Data;
  std::shared_ptr<Data> data_;
  std::jthread thread_;
};
Watch native_watch(Store&, DocumentHandle, Watch::Notify);
Watch derive(Store&, DocumentHandle, std::function<Value(Value)>);
Watch live_query(Store&, std::vector<DocumentHandle>, Watch::Compute,
                 std::function<void(Value)>);
}  // namespace zeta::framework::objects
