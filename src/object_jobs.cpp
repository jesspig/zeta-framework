#include "zeta/framework/object_jobs.hpp"

#include <algorithm>
namespace zeta::framework::objects {
JobRunner::JobRunner(JobHandler handler, std::uint64_t generation,
                     std::uint64_t max_attempts)
    : handler_(std::move(handler)),
      generation_(generation),
      max_attempts_(max_attempts) {
  if (!handler_) throw std::runtime_error("INVALID_JOB_HANDLER");
}
std::shared_ptr<const JobRecord> JobRunner::enqueue(std::string key,
                                                    Value payload) {
  std::lock_guard l(mutex_);
  if (closed_) throw std::runtime_error("JOB_RUNNER_CLOSED");
  if (key.empty()) throw std::runtime_error("INVALID_JOB_KEY");
  auto& item = records_[key];
  if (!item) {
    item = std::make_shared<JobRecord>(JobRecord{key, key, std::move(payload)});
    order_.push_back(key);
  }
  return item;
}
void JobRunner::run() {
  std::unique_lock l(mutex_);
  if (closed_) throw std::runtime_error("JOB_RUNNER_CLOSED");
  std::vector<std::shared_ptr<JobRecord>> batch;
  for (auto& k : order_)
    if (records_.at(k)->status == "queued") batch.push_back(records_.at(k));
  for (auto& item : batch) {
    if (item->status != "queued") continue;
    item->status = "running";
    auto token = ++item->attempts;
    ++running_;
    l.unlock();
    std::exception_ptr error;
    Value result;
    try {
      result = handler_(item->payload, {item->key, generation_, token});
    } catch (...) {
      error = std::current_exception();
    }
    l.lock();
    --running_;
    if (item->attempts != token || item->status != "running") continue;
    if (error) {
      item->error = error;
      item->status = token < max_attempts_ ? "queued" : "failed";
    } else {
      item->result = std::move(result);
      item->status = "done";
    }
  }
}
std::optional<JobRecord> JobRunner::record(const std::string& key) const {
  std::lock_guard l(mutex_);
  if (!records_.contains(key)) return {};
  return *records_.at(key);
}
std::optional<std::string> JobRunner::status(const std::string& key) const {
  std::lock_guard l(mutex_);
  if (!records_.contains(key)) return {};
  return records_.at(key)->status;
}
std::size_t JobRunner::active() const {
  std::lock_guard l(mutex_);
  return running_;
}
std::size_t JobRunner::pending() const {
  std::lock_guard l(mutex_);
  return std::ranges::count_if(
      records_, [](auto& entry) { return entry.second->status == "queued"; });
}
void JobRunner::crash() {
  std::lock_guard l(mutex_);
  for (auto& [_, item] : records_)
    if (item->status == "running") item->status = "queued";
}
void JobRunner::close() {
  std::lock_guard l(mutex_);
  closed_ = true;
}
struct Watch::Data {
  std::mutex mutex;
  Value value;
  std::uint64_t version = 0;
  std::exception_ptr error;
};
Watch::Watch(Store& store, std::vector<DocumentHandle> handles, Compute compute,
             Notify notify, bool deduplicate)
    : data_(std::make_shared<Data>()) {
  std::vector<std::uint64_t> versions;
  for (auto& h : handles) versions.push_back(store.version(h.table()));
  if (!versions.empty()) data_->version = versions.front();
  data_->value = compute();
  auto fingerprint = deduplicate ? hash_value(data_->value) : "";
  thread_ = std::jthread(
      [data = data_, &store, handles = std::move(handles),
       versions = std::move(versions), compute = std::move(compute),
       notify = std::move(notify), deduplicate,
       fingerprint = std::move(fingerprint)](std::stop_token stop) mutable {
        try {
          while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (stop.stop_requested() || store.closed()) return;
            for (std::size_t i = 0; i < handles.size(); ++i) {
              auto version = store.version(handles[i].table());
              if (versions[i] == version) continue;
              versions[i] = version;
              auto value = compute();
              if (deduplicate) {
                auto hash = hash_value(value);
                if (hash == fingerprint) continue;
                fingerprint = std::move(hash);
              }
              {
                std::lock_guard lock(data->mutex);
                data->value = value;
                data->version = version;
              }
              if (notify) notify(value, version);
              if (stop.stop_requested()) return;
            }
          }
        } catch (...) {
          std::lock_guard lock(data->mutex);
          data->error = std::current_exception();
        }
      });
}
void Watch::stop() {
  thread_.request_stop();
  if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
    thread_.join();
}
Value Watch::value() const {
  std::lock_guard lock(data_->mutex);
  if (data_->error) std::rethrow_exception(data_->error);
  return data_->value;
}
std::uint64_t Watch::version() const {
  std::lock_guard lock(data_->mutex);
  if (data_->error) std::rethrow_exception(data_->error);
  return data_->version;
}
Watch native_watch(Store& store, DocumentHandle h, Watch::Notify fn) {
  return Watch(
      store, {h}, [&store, h] { return store.read(h.table()); }, std::move(fn),
      false);
}
Watch derive(Store& store, DocumentHandle h,
             std::function<Value(Value)> compute) {
  return Watch(
      store, {h},
      [&store, h, compute = std::move(compute)] {
        return compute(store.read(h.table()));
      },
      {}, false);
}
Watch live_query(Store& store, std::vector<DocumentHandle> handles,
                 Watch::Compute compute, std::function<void(Value)> fn) {
  return Watch(
      store, std::move(handles), std::move(compute),
      [fn = std::move(fn)](Value v, std::uint64_t) { fn(v); }, true);
}
}  // namespace zeta::framework::objects
