#include "test_framework.hpp"

#include "zeta/framework/service_plugin.hpp"

using namespace zeta::framework;

int main() {
  // Keys are stable singletons with symbol identity.
  CHECK(log_key().identity() == log_key().identity());
  CHECK(log_key() != trace_key());
  CHECK(trace_key() != metrics_key());
  CHECK_EQ(log_key().name(), std::string("@framework/log"));
  CHECK_EQ(trace_key().name(), std::string("@framework/trace"));
  CHECK_EQ(metrics_key().name(), std::string("@framework/metrics"));

  zeta::runtime::Runtime runtime;
  EventBus bus;
  Context ctx(runtime, bus, "svc-realm");
  Observability observability;
  observability.set_minimum_level(zeta::runtime::LogLevel::Trace);

  // define_service_plugin provides all three keys; services work.
  {
    auto bundle = define_service_plugin(ctx, observability);
    CHECK(ctx.has(log_key()));
    CHECK(ctx.has(trace_key()));
    CHECK(ctx.has(metrics_key()));

    bundle.services.log.info("svc", "via-log-service");
    bundle.services.log.error("svc", "via-log-service-error");
    CHECK_EQ(observability.log_count(), std::size_t{2});

    const auto span = bundle.services.trace.start_span("op");
    CHECK(span != 0);
    CHECK(bundle.services.trace.end_span(span));
    CHECK(!bundle.services.trace.end_span(span));
    CHECK(!bundle.services.trace.end_span(9999));

    bundle.services.metrics.inc("requests");
    bundle.services.metrics.inc("requests", 4);
    bundle.services.metrics.observe("latency", 12.5);
    CHECK_EQ(bundle.services.metrics.counter("requests"), std::int64_t{5});
    CHECK_EQ(bundle.services.metrics.counter("missing"), std::int64_t{0});
    auto observed = bundle.services.metrics.last_observation("latency");
    CHECK(observed.has_value());
    if (observed) CHECK(*observed == 12.5);
    CHECK(!bundle.services.metrics.last_observation("missing").has_value());

    bundle.dispose_all();
    CHECK(!ctx.has(log_key()));
    CHECK(!ctx.has(trace_key()));
    CHECK(!ctx.has(metrics_key()));
    // Disposal is idempotent.
    bundle.dispose_all();
    CHECK(!ctx.has(log_key()));
  }

  // Trace service records reached the facade sink.
  {
    bool saw_span_start = false;
    bool saw_span_end = false;
    for (const auto& record : observability.records()) {
      if (record.message == "span-start:op") saw_span_start = true;
      if (record.message == "span-end:op") saw_span_end = true;
    }
    CHECK(saw_span_start);
    CHECK(saw_span_end);
  }

  // Noop services discard everything and report neutral values.
  {
    auto noop = create_noop_services();
    noop.log.info("x", "discarded");
    noop.log.emit(zeta::runtime::LogLevel::Error, "x", "discarded");
    CHECK_EQ(noop.trace.start_span("anything"), std::uint64_t{0});
    CHECK(!noop.trace.end_span(1));
    noop.metrics.inc("requests", 10);
    noop.metrics.observe("latency", 3.0);
    CHECK_EQ(noop.metrics.counter("requests"), std::int64_t{0});
    CHECK(!noop.metrics.last_observation("latency").has_value());
  }

  // A default-constructed LogService is a silent noop.
  {
    LogService empty;
    const std::size_t before = observability.log_count();
    empty.info("x", "nowhere");
    CHECK_EQ(observability.log_count(), before);
  }

  return zftest::finish();
}