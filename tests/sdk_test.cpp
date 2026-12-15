#include "test_framework.hpp"

#include <stdexcept>

#include "zeta/framework/sdk.hpp"
#include "zeta/runtime/json.hpp"

using namespace zeta::framework;

namespace {

int describe_calls = 0;

ExtensionBuilder& describe_counted() {
  ++describe_calls;
  static ExtensionBuilder builder("ext.counted");
  builder.contribute(ContributionKind::Service, "counted.svc",
                     Value::object({{"interface", Value::string("counted.if")}}));
  return builder;
}

struct Capture {
  std::vector<std::string> kinds;
  std::vector<std::string> names;
  std::vector<std::string> payloads;
};

int capture_register(void* ctx, const char* kind, const char* name,
                     const char* payload, char* error_buffer,
                     std::size_t error_capacity) {
  (void)error_buffer;
  (void)error_capacity;
  auto* capture = static_cast<Capture*>(ctx);
  capture->kinds.emplace_back(kind != nullptr ? kind : "");
  capture->names.emplace_back(name != nullptr ? name : "");
  capture->payloads.emplace_back(payload != nullptr ? payload : "");
  return 0;
}

}  // namespace

int main() {
  // Builder defaults come from the pinned compile definitions.
  {
    ExtensionBuilder builder("ext.defaults");
    CHECK_EQ(builder.id(), std::string("ext.defaults"));
    CHECK_EQ(builder.abi_version(), ZETA_EXTENSION_ABI_VERSION);
    CHECK(builder.init_level() == static_cast<InitLevel>(ZETA_EXTENSION_INIT_LEVEL));
    CHECK(builder.contributions().empty());
  }

  // Typed and wire-name contributions accumulate in order.
  {
    ExtensionBuilder builder("ext.b");
    builder.abi_version(1).init_level(InitLevel::Ready);
    builder.contribute(ContributionKind::Service, "b.svc",
                       Value::object({{"interface", Value::string("b.if")}}));
    builder.contribute("command", "b.cmd",
                       Value::object({{"id", Value::string("b.cmd")}}));
    auto descriptor = builder.descriptor();
    CHECK_EQ(descriptor.id, std::string("ext.b"));
    CHECK_EQ(descriptor.abi_version, 1u);
    CHECK(descriptor.init_level == InitLevel::Ready);
    CHECK_EQ(descriptor.contributions.size(), std::size_t{2});
    CHECK(descriptor.contributions[1].kind == ContributionKind::Command);
  }

  // Unknown wire kind is an author error and throws.
  {
    ExtensionBuilder builder("ext.bad");
    bool threw = false;
    try {
      builder.contribute("no-such-kind", "x", Value::object({}));
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    CHECK(builder.contributions().empty());
  }

  // builder_instance runs describe exactly once.
  {
    auto& first = detail::builder_instance(&describe_counted);
    auto& second = detail::builder_instance(&describe_counted);
    CHECK(&first == &second);
    CHECK_EQ(describe_calls, 1);
    CHECK_EQ(first.id(), std::string("ext.counted"));
    CHECK_EQ(first.contributions().size(), std::size_t{1});
  }

  // Entry init forwards every contribution through the host callback;
  // a missing host is a clean -1.
  {
    ExtensionBuilder builder("ext.entry");
    builder.contribute(ContributionKind::Observer, "entry.obs",
                       Value::object({{"event", Value::string("entry.event")}}));
    builder.contribute(ContributionKind::Resource, "entry.res",
                       Value::object({{"category", Value::string("prompts")},
                                      {"content", Value::string("prompt body")}}));
    CHECK_EQ(detail::extension_entry_init(builder, nullptr), -1);
    Capture capture;
    zeta_host_services host{};
    host.abi_version = ZETA_HOST_EXTENSION_ABI_VERSION;
    host.ctx = &capture;
    host.register_contribution = &capture_register;
    CHECK_EQ(detail::extension_entry_init(builder, &host), 0);
    CHECK_EQ(capture.kinds.size(), std::size_t{2});
    if (capture.kinds.size() == 2) {
      CHECK_EQ(capture.kinds[0], std::string("observer"));
      CHECK_EQ(capture.names[0], std::string("entry.obs"));
      CHECK_EQ(capture.kinds[1], std::string("resource"));
      auto parsed = zeta::runtime::parse_json(capture.payloads[1]);
      CHECK(parsed.ok());
      if (parsed.ok()) {
        const Value* category = parsed.value->find("category");
        CHECK(category != nullptr);
        if (category != nullptr) {
          CHECK_EQ(*category->as_string(), std::string("prompts"));
        }
      }
    }
    CHECK_EQ(detail::extension_entry_shutdown(), 0);
  }

  return zftest::finish();
}