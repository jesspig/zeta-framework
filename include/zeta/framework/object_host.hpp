#pragma once
#include <any>
#include <chrono>
#include <set>

#include "zeta/framework/context.hpp"
namespace zeta::framework::objects {
using Strings = std::vector<std::string>;
using Realm = std::shared_ptr<const std::string>;
inline Realm make_realm(std::string label) {
  return std::make_shared<const std::string>(std::move(label));
}
struct Principal {
  std::string user_id, space_id;
  Realm realm;
};
struct Origin {
  std::optional<std::string> kind, scheme, host, method;
  std::optional<int> port;
  Strings path_segments;
};
using Origins = std::vector<Origin>;
struct Grant {
  std::string id;
  Principal principal;
  Realm realm;
  Strings resources;
  std::optional<Strings> actions;
  std::optional<Origins> origins;
};
Grant grant_for(Principal, Strings, std::optional<std::string> id = {},
                std::optional<Strings> actions = {},
                std::optional<Origins> origins = {});
struct Admission {
  std::optional<Principal> principal;
  std::optional<Grant> grant;
  std::optional<Origin> origin;
  std::optional<std::string> resource, action;
  std::optional<std::set<std::string>> revoked;
};
struct Decision {
  std::string reason{}, detail{};
  bool allowed() const { return reason.empty(); }
};
using Policy = std::function<Decision(const Admission&)>;
Decision decide_admission(const Admission&, const Policy& policy = {});
struct AdmissionError : std::runtime_error {
  explicit AdmissionError(const Decision&);
  std::string reason;
};
void assert_admitted(const Decision&);
struct TimeoutError : std::runtime_error {
  TimeoutError() : runtime_error("OBJECT_RELOAD_TIMEOUT") {}
};
struct ReleasedError : std::runtime_error {
  ReleasedError() : runtime_error("OBJECT_RELEASED") {}
};
std::string classify_object_error(std::exception_ptr);
struct ObjectEvent {
  std::string kind, contract{};
  Generation generation{};
  std::string principal{}, realm{}, error_class{}, detail{};
  std::int64_t ts = 0;
};
class Telemetry {
 public:
  explicit Telemetry(std::function<void(ObjectEvent)> callback = {})
      : callback_(std::move(callback)) {}
  void emit(ObjectEvent);
  std::vector<ObjectEvent> events() const;
  void clear();

 private:
  mutable std::mutex mutex_;
  std::vector<ObjectEvent> events_;
  std::function<void(ObjectEvent)> callback_;
};
struct HostCore;
struct Lease;
class Reference {
 public:
  std::string state() const;
  std::string reason() const;
  std::any value() const;
  std::uint64_t generation() const;
  std::exception_ptr error() const;
  std::shared_future<void> ready() const;
  bool released() const;
  void release() const;

 private:
  friend struct HostCore;
  explicit Reference(std::shared_ptr<Lease> lease) : lease_(std::move(lease)) {}
  std::shared_ptr<Lease> lease_;
};
struct Self {
  std::optional<Principal> principal;
  std::function<Reference(Contract, Value, Admission)> acquire;
  Reference get(Contract c, Value params = {}, Admission call = {}) const {
    return acquire(c, params, call);
  }
};
struct Product {
  std::any value;
  std::function<void()> dispose{};
};
class Factory {
 public:
  using Fn =
      std::function<Product(const Value&, const Self&, const Admission&)>;
  template <class F>
    requires(!std::same_as<std::remove_cvref_t<F>, Factory>)
  Factory(F&& f) : fn(std::make_shared<const Fn>(std::forward<F>(f))) {}
  std::shared_ptr<const Fn> fn;
};
struct ServeOptions {
  Realm realm{};
  std::optional<Principal> principal{};
  std::optional<Origins> origins{};
  Policy admission{};
  std::vector<Contract> dependencies{};
  std::optional<std::string> digest{}, version{};
};
using References = std::vector<Reference>;
struct FacetHost {
  std::function<void(Contract, Factory, ServeOptions)> register_provider;
  std::function<References(Contract)> references;
  Self self;
  void serve(Contract c, Factory f, ServeOptions options = {}) const {
    register_provider(c, f, options);
  }
};
struct Facet {
  std::string name;
  std::function<void(FacetHost&)> setup;
};
using Facets = std::vector<Facet>;
struct LoadReport {
  Strings loaded;
};
struct ReloadReport {
  Strings restarted, retried, ended, parked, failed;
};
struct HostOptions {
  std::shared_ptr<Context> context{};
  std::optional<Principal> principal{};
  Realm realm{};
  std::shared_ptr<Telemetry> telemetry{};
  std::function<void(std::exception_ptr, ObjectEvent)> on_error{};
  std::chrono::milliseconds drain_timeout{5000};
};
class Host {
 public:
  explicit Host(HostOptions options = {});
  ~Host();
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;
  void serve(Contract, Factory, ServeOptions options = {});
  LoadReport load(Facets);
  ReloadReport reload();
  ReloadReport reload(Facets);
  Decision route(Contract, Admission call = {}) const;
  Reference get(Contract, Value params = {}, Admission call = {});
  Reference hold(Contract, Value params = {}, Admission call = {});
  References references(Contract) const;
  std::shared_ptr<Telemetry> telemetry() const;
  void close();

 private:
  std::shared_ptr<HostCore> core_;
};
}  // namespace zeta::framework::objects
