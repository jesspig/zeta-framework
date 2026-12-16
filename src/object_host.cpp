#include "zeta/framework/object_host.hpp"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <thread>
namespace zeta::framework::objects {
Grant grant_for(Principal p, Strings resources, std::optional<std::string> id,
                std::optional<Strings> actions,
                std::optional<Origins> origins) {
  return {id.value_or("grant:" + p.space_id + ":" + p.user_id),
          p,
          p.realm,
          std::move(resources),
          actions,
          origins};
}
static bool matches(const Origin& r, Origin a) {
  if (a.method)
    for (auto& c : *a.method)
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return (!r.kind || r.kind == a.kind) && (!r.host || r.host == a.host) &&
         (!r.scheme || r.scheme == a.scheme) &&
         (!r.method || r.method == a.method) && (!r.port || r.port == a.port) &&
         r.path_segments.size() <= a.path_segments.size() &&
         std::equal(r.path_segments.begin(), r.path_segments.end(),
                    a.path_segments.begin());
}
static bool allows(const Strings& rules, const std::string& key) {
  return std::ranges::any_of(rules,
                             [&](auto& v) { return v == "*" || v == key; });
}
static bool same(const Principal& a, const Principal& b) {
  return a.user_id == b.user_id && a.space_id == b.space_id;
}
Decision decide_admission(const Admission& a, const Policy& policy) {
  if (!a.principal) return {"MISSING_PRINCIPAL"};
  if (!a.grant) return {"MISSING_GRANT"};
  auto& g = *a.grant;
  auto& p = *a.principal;
  if (!p.realm || g.realm != p.realm || g.principal.realm != p.realm)
    return {"REALM_MISMATCH"};
  if (!same(g.principal, p)) return {"PRINCIPAL_MISMATCH"};
  if (a.revoked && a.revoked->contains(g.id)) return {"GRANT_REVOKED"};
  if (a.resource && !allows(g.resources, *a.resource))
    return {"RESOURCE_FORBIDDEN", *a.resource};
  if (a.action && g.actions && !allows(*g.actions, *a.action))
    return {"ACTION_FORBIDDEN", *a.action};
  if (a.origin && g.origins && !std::ranges::any_of(*g.origins, [&](auto& r) {
        return matches(r, *a.origin);
      }))
    return {"ORIGIN_FORBIDDEN"};
  return policy ? policy(a) : Decision{};
}
AdmissionError::AdmissionError(const Decision& d)
    : runtime_error(d.detail.empty() ? "ADMISSION_DENIED: " + d.reason
                                     : d.detail),
      reason(d.reason) {}
void assert_admitted(const Decision& d) {
  if (!d.allowed()) throw AdmissionError(d);
}
std::string classify_object_error(std::exception_ptr e) {
  try {
    if (e) std::rethrow_exception(e);
  } catch (const ContractError&) {
    return "CONTRACT";
  } catch (const AdmissionError&) {
    return "ADMISSION";
  } catch (const TimeoutError&) {
    return "TIMEOUT";
  } catch (const ReleasedError&) {
    return "LIFECYCLE";
  } catch (const std::exception& ex) {
    for (auto s : {"FIBER_", "UNLOADING", "DISPOSED", "OBJECT_RELEASED"})
      if (std::string_view(ex.what()).find(s) != std::string_view::npos)
        return "LIFECYCLE";
  } catch (...) {
  }
  return "FACTORY";
}
void Telemetry::emit(ObjectEvent e) {
  {
    std::lock_guard lock(mutex_);
    events_.push_back(e);
  }
  if (callback_) callback_(e);
}
std::vector<ObjectEvent> Telemetry::events() const {
  std::lock_guard lock(mutex_);
  return events_;
}
void Telemetry::clear() {
  std::lock_guard lock(mutex_);
  events_.clear();
}
static std::string join(const Strings& v) {
  std::string s;
  for (auto& item : v) {
    if (!s.empty()) s += ",";
    s += item;
  }
  return s;
}
static std::string label(const Realm& r) {
  return r ? "Symbol(" + *r + ")" : "";
}
struct Provider {
  Contract contract;
  Factory factory;
  ServeOptions options;
};
using Providers = std::map<std::string, Provider>;
struct Attempt {
  std::optional<Provider> provider;
  std::optional<ContextFiber> fiber;
  bool started = false, retired = false;
  Value params;
  Contract contract;
  Admission call;
  std::uint64_t generation = 0;
  std::string state = "loading", reason;
  std::exception_ptr error;
  std::any value;
  std::promise<void> signal;
  std::shared_future<void> ready = signal.get_future().share();
  std::vector<std::weak_ptr<Lease>> leases;
  void transition(std::string next) {
    bool first = state == "loading";
    state = next;
    if (first) signal.set_value();
  }
};
using Mutex = std::recursive_mutex;
struct Lease {
  std::shared_ptr<Mutex> mutex;
  std::shared_ptr<Attempt> attempt;
  bool released = false;
  std::weak_ptr<HostCore> owner;
};
std::string Reference::state() const {
  std::lock_guard l(*lease_->mutex);
  return lease_->released ? "ended" : lease_->attempt->state;
}
std::string Reference::reason() const {
  std::lock_guard l(*lease_->mutex);
  return lease_->released ? "" : lease_->attempt->reason;
}
std::any Reference::value() const {
  std::lock_guard l(*lease_->mutex);
  return state() == "live" ? lease_->attempt->value : std::any{};
}
std::uint64_t Reference::generation() const {
  return lease_->attempt->generation;
}
std::exception_ptr Reference::error() const {
  std::lock_guard l(*lease_->mutex);
  return lease_->released ? nullptr : lease_->attempt->error;
}
std::shared_future<void> Reference::ready() const {
  return lease_->attempt->ready;
}
bool Reference::released() const {
  std::lock_guard l(*lease_->mutex);
  return lease_->released;
}
struct HostCore : std::enable_shared_from_this<HostCore> {
  std::shared_ptr<Mutex> mutex = std::make_shared<Mutex>();
  HostOptions options;
  Providers providers;
  bool closed = false;
  void emit(ObjectEvent& e) {
    e.ts = std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
               .count();
    options.telemetry->emit(e);
  }
  void emit(ObjectEvent&& e) { emit(e); }
  void add(Providers& dest, Contract c, Factory f, ServeOptions o) {
    assert_contract(c);
    if (!f.fn || !*f.fn) throw std::runtime_error("INVALID_OBJECT_FACTORY");
    if (!dest.emplace(c.fingerprint(), Provider{c, f, o}).second)
      throw std::runtime_error("PROVIDER_DUPLICATE: " + c.name());
    emit({"serve", c.name()});
  }
  Decision route(Contract c, Admission a) {
    assert_contract(c);
    if (closed) return {"GRANT_REVOKED", "HOST_CLOSED"};
    auto it = providers.find(c.fingerprint());
    if (it == providers.end()) return {"RESOURCE_FORBIDDEN", "NO_PROVIDER"};
    auto& o = it->second.options;
    if (!a.principal) a.principal = options.principal;
    if (o.realm && (!a.principal || a.principal->realm != o.realm))
      return {"REALM_MISMATCH", label(o.realm)};
    if (o.principal && (!a.principal || !same(*a.principal, *o.principal)))
      return {"PRINCIPAL_MISMATCH"};
    if (o.origins && a.origin && !std::ranges::any_of(*o.origins, [&](auto& r) {
          return r.kind == a.origin->kind && r.host == a.origin->host;
        }))
      return {"ORIGIN_FORBIDDEN"};
    a.resource = c.name();
    if (!a.action) a.action = "get";
    return decide_admission(a, o.admission);
  }
  std::set<std::shared_ptr<Lease>> leases;
  Reference bind(std::shared_ptr<Attempt> a) {
    auto lease =
        std::make_shared<Lease>(Lease{mutex, a, false, weak_from_this()});
    if (a->provider && !closed) leases.insert(lease);
    std::erase_if(a->leases, [](auto& w) { return w.expired(); });
    a->leases.push_back(lease);
    auto& p = a->call.principal;
    emit({"get", a->contract.name(), a->generation, p ? p->user_id : "",
          p ? label(p->realm) : ""});
    return Reference(lease);
  }
  std::shared_ptr<Context> context;
  std::map<std::string, std::shared_ptr<Attempt>> current;
  Strings order;
  std::uint64_t generation = 0;
  std::vector<std::shared_ptr<Attempt>> retired;
  std::condition_variable_any changed;
  std::set<std::string> gated;
  std::vector<std::future<void>> workers;
  std::string key(Contract c, const Value& params) {
    auto& p = options.principal;
    return (p ? p->space_id + ":" + p->user_id : "anonymous") + ":" +
           (options.realm ? *options.realm : "anonymous") + "|" + c.name() +
           "@" + c.version() + ":" + canonical_string(params);
  }
  void dispose(std::shared_ptr<Attempt> t) {
    if (t->state != "ended") t->transition("ended");
    if (t->fiber) {
      auto f = std::move(*t->fiber);
      t->fiber.reset();
      f.remove();
    }
    t->value.reset();
  }
  void collect(std::shared_ptr<Attempt> t) {
    if (!t->retired) return;
    for (auto& w : t->leases)
      if (auto l = w.lock(); l && !l->released) return;
    dispose(t);
    std::erase(retired, t);
  }
  void failure(std::shared_ptr<Attempt> t, std::string kind) {
    std::string msg = "unknown";
    try {
      std::rethrow_exception(t->error);
    } catch (const std::exception& e) {
      msg = e.what();
    } catch (...) {
    }
    auto& p = t->call.principal;
    ObjectEvent event{"error",
                      t->contract.name(),
                      t->generation,
                      "",
                      p ? label(p->realm) : "",
                      classify_object_error(t->error),
                      kind + ":" + t->contract.name() + ":" + msg};
    emit(event);
    if (options.on_error) options.on_error(t->error, event);
  }
  Self self(Admission base) {
    return {base.principal,
            [weak = weak_from_this(), base](Contract c, Value v, Admission a) {
              auto host = weak.lock();
              if (!host) throw ReleasedError();
              if (!a.principal) a.principal = base.principal;
              if (!a.grant) a.grant = base.grant;
              if (!a.origin) a.origin = base.origin;
              if (!a.resource) a.resource = base.resource;
              if (!a.action) a.action = base.action;
              if (!a.revoked) a.revoked = base.revoked;
              return host->acquire(c, v, a);
            }};
  }
  void execute(std::shared_ptr<Attempt> t) {
    try {
      auto& provider = *t->provider;
      assert_admitted(decide_admission(t->call, provider.options.admission));
      auto product = (*provider.factory.fn)(t->params, self(t->call), t->call);
      std::unique_lock lock(*mutex);
      if (closed || t->state == "ended") {
        lock.unlock();
        if (product.dispose) product.dispose();
        return;
      }
      Component component;
      component.name = "object:" + t->contract.name();
      component.version =
          provider.options.version.value_or(t->contract.version());
      component.apply = [dispose = std::move(product.dispose)](Context&,
                                                               const auto&) {
        return runtime::Effect::disposer(
            [dispose]() -> std::optional<runtime::EffectError> {
              if (dispose) dispose();
              return {};
            });
      };
      t->fiber = context->use(std::move(component));
      if (t->fiber->ready) throw std::runtime_error(t->fiber->ready->message);
      t->value = std::move(product.value);
      t->transition("live");
      for (auto& [_, next] : current)
        if (!next->started && next->state == "loading" && !next->retired)
          start(next);
    } catch (...) {
      std::lock_guard lock(*mutex);
      if (t->state != "loading") return;
      t->error = std::current_exception();
      t->transition("failed");
      failure(t, "get");
    }
  }
  void start(std::shared_ptr<Attempt> t) {
    Strings missing;
    for (auto& dep : t->provider->options.dependencies) {
      if (!std::ranges::any_of(current, [&](auto& pair) {
            return pair.second->contract.fingerprint() == dep.fingerprint() &&
                   pair.second->state == "live";
          }))
        missing.push_back(dep.name());
    }
    if (!missing.empty()) {
      if (t->reason.empty()) {
        t->reason = "PARKED:" + join(missing);
        emit(
            {"park", t->contract.name(), t->generation, "", "", "", t->reason});
      }
      return;
    }
    t->started = true;
    std::erase_if(workers, [](auto& f) {
      return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    workers.push_back(
        std::async(std::launch::async, [this, t] { execute(t); }));
  }
  std::shared_ptr<Attempt> create(const std::string& k, Provider provider,
                                  Value v, Admission a) {
    auto t = std::make_shared<Attempt>();
    t->contract = provider.contract;
    t->provider = provider;
    t->call = a;
    t->params = v;
    t->generation = ++generation;
    current[k] = t;
    start(t);
    return t;
  }
  Reference acquire(Contract c, Value v, Admission a) {
    std::unique_lock lock(*mutex);
    auto d = route(c, a);
    auto t = std::make_shared<Attempt>();
    t->contract = c;
    if (closed) {
      t->reason = "HOST_CLOSED";
      t->transition("ended");
      return bind(t);
    }
    if (!d.allowed()) {
      emit({"admission",
            c.name(),
            {},
            a.principal ? a.principal->user_id : "",
            "",
            "ADMISSION",
            d.reason});
      t->reason = d.reason;
      t->error = std::make_exception_ptr(AdmissionError(d));
      t->transition("denied");
      return bind(t);
    }
    auto k = key(c, v);
    if (!current.contains(k)) {
      if (!a.principal) a.principal = options.principal;
      order.push_back(k);
      auto next = create(k, providers.at(c.fingerprint()), v, a);
      emit({"load", c.name(), next->generation});
      return bind(next);
    }
    if (!changed.wait_for(lock, options.drain_timeout,
                          [&] { return !gated.contains(k) || closed; })) {
      t->generation = current.at(k)->generation;
      t->reason = "TIMEOUT";
      t->error = std::make_exception_ptr(TimeoutError());
      t->transition("failed");
      return bind(t);
    }
    if (closed) {
      t->generation = current.at(k)->generation;
      t->reason = "HOST_CLOSED";
      t->transition("ended");
      return bind(t);
    }
    return bind(current.at(k));
  }
  References refs(Contract c) {
    assert_contract(c);
    References out;
    for (auto& k : order) {
      auto t = current.at(k);
      if (t->contract.fingerprint() == c.fingerprint())
        for (auto& w : t->leases)
          if (auto l = w.lock(); l && !l->released) out.push_back(Reference(l));
    }
    return out;
  }
  std::mutex reload_mutex;
  ReloadReport reload(std::optional<Facets> facets) {
    std::lock_guard serial(reload_mutex);
    std::unique_lock lock(*mutex);
    if (closed) throw std::runtime_error("HOST_CLOSED");
    Providers staged;
    if (facets)
      setup(*facets, staged);
    else
      staged = providers;
    ReloadReport report;
    auto keys = order;
    for (auto& k : keys) {
      auto old = current.at(k);
      auto c = old->contract;
      auto it = staged.find(c.fingerprint());
      if (it == staged.end()) {
        old->retired = true;
        retired.push_back(old);
        old->transition("ended");
        collect(old);
        auto ended = std::make_shared<Attempt>();
        ended->contract = c;
        ended->generation = old->generation;
        ended->reason = "PROVIDER_REMOVED";
        ended->transition("ended");
        current[k] = ended;
        emit({"end", c.name(), old->generation});
        report.ended.push_back(k);
        continue;
      }
      auto& next = it->second;
      if (old->state == "live" &&
          old->provider->factory.fn == next.factory.fn &&
          old->provider->options.digest == next.options.digest &&
          old->provider->options.version == next.options.version)
        continue;
      bool retry = old->state == "failed";
      gated.insert(k);
      retired.push_back(old);
      auto t = create(k, next, old->params, old->call);
      lock.unlock();
      t->ready.wait();
      lock.lock();
      gated.erase(k);
      changed.notify_all();
      if (closed) throw std::runtime_error("HOST_CLOSED");
      if (t->state == "live") {
        old->retired = true;
        collect(old);
        emit({retry ? "retry" : "restart", c.name(), t->generation});
        (retry ? report.retried : report.restarted).push_back(k);
      } else {
        current[k] = old;
        std::erase(retired, old);
        report.failed.push_back(k);
        failure(t, "reload");
        dispose(t);
      }
    }
    providers = std::move(staged);
    return report;
  }
  LoadReport setup(Facets fs, Providers& dest) {
    LoadReport r;
    FacetHost h{
        [&](Contract c, Factory f, ServeOptions o) { add(dest, c, f, o); },
        [&](Contract c) { return refs(c); }, self({})};
    for (auto& f : fs) {
      if (!f.setup) throw std::runtime_error("INVALID_FACET");
      f.setup(h);
      r.loaded.push_back(f.name);
    }
    return r;
  }
};
void Reference::release() const {
  std::lock_guard lock(*lease_->mutex);
  if (lease_->released) return;
  lease_->released = true;
  if (auto h = lease_->owner.lock()) {
    auto t = lease_->attempt;
    h->leases.erase(lease_);
    h->emit({"release", t->contract.name(), t->generation});
    h->collect(t);
  }
}
Host::Host(HostOptions o) : core_(std::make_shared<HostCore>()) {
  if (!o.telemetry) o.telemetry = std::make_shared<Telemetry>();
  ContextOptions ctx;
  if (o.realm) ctx.realm = runtime::make_realm(*o.realm);
  core_->context = o.context ? o.context : std::make_shared<Context>(ctx);
  core_->options = std::move(o);
}
Host::~Host() { close(); }
void Host::close() {
  std::unique_lock l(*core_->mutex);
  if (core_->closed) return;
  core_->closed = true;
  for (auto& [_, t] : core_->current) core_->dispose(t);
  auto retired = std::move(core_->retired);
  for (auto& t : retired) core_->dispose(t);
  core_->leases.clear();
  core_->changed.notify_all();
  if (!core_->options.context) core_->context->dispose();
  l.unlock();
  for (auto& f : core_->workers) f.wait();
}
ReloadReport Host::reload() { return core_->reload(std::nullopt); }
ReloadReport Host::reload(Facets fs) { return core_->reload(std::move(fs)); }
LoadReport Host::load(Facets fs) {
  std::lock_guard l(*core_->mutex);
  if (core_->closed) throw std::runtime_error("HOST_CLOSED");
  auto r = core_->setup(fs, core_->providers);
  core_->emit({"load", "", {}, "", "", "", join(r.loaded)});
  return r;
}
void Host::serve(Contract c, Factory f, ServeOptions o) {
  std::lock_guard l(*core_->mutex);
  if (core_->closed) throw std::runtime_error("HOST_CLOSED");
  core_->add(core_->providers, c, f, o);
}
Decision Host::route(Contract c, Admission a) const {
  std::lock_guard l(*core_->mutex);
  return core_->route(c, a);
}
References Host::references(Contract c) const {
  std::lock_guard l(*core_->mutex);
  return core_->refs(c);
}
Reference Host::get(Contract c, Value v, Admission a) {
  return core_->acquire(c, v, a);
}
Reference Host::hold(Contract c, Value v, Admission a) {
  auto r = get(c, v, a);
  core_->emit({"hold", c.name()});
  return r;
}
std::shared_ptr<Telemetry> Host::telemetry() const {
  return core_->options.telemetry;
}
}  // namespace zeta::framework::objects
