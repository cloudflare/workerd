// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/headers.h>
#include <workerd/io/features.h>
#include <workerd/jsg/memory.h>
#include <workerd/jsg/ser.h>
#include <workerd/tests/test-fixture.h>

#include <v8-profiler.h>

#include <kj/test.h>
#include <kj/thread.h>

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace workerd::api {
namespace {

// Reference model implementing Fetch Headers semantics independently from Headers::Storage so
// randomized differential tests exercise every operation (from kj::HttpHeaders, copies,
// CoW mutations, deletes, compaction, and >64 indexed sets).

constexpr kj::StringPtr NAMES[] = {
  "Content-Type"_kj,
  "content-type"_kj,
  "CONTENT-TYPE"_kj,
  "Accept"_kj,
  "accept-encoding"_kj,
  "Set-Cookie"_kj,
  "set-cookie"_kj,
  "Cookie"_kj,
  "Host"_kj,
  "Vary"_kj,
  "x-foo"_kj,
  "X-Foo"_kj,
  "X-FOO"_kj,
  "X-Bar"_kj,
  "x-bar"_kj,
  "zeta"_kj,
  "Alpha"_kj,
  "alpha"_kj,
  "X-Indexed"_kj,
  "x-indexed"_kj,
  "Cf-Ray"_kj,
  "a"_kj,
  "Z"_kj,
};

// The names in NAMES that have a CommonHeaderName, in ID order.
constexpr kj::StringPtr COMMON_NAMES[] = {
  "accept-encoding"_kj,
  "accept"_kj,
  "content-type"_kj,
  "cookie"_kj,
  "host"_kj,
  "set-cookie"_kj,
  "vary"_kj,
};

struct Random {
  uint64_t state;
  uint next(uint bound) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state % bound;
  }
};

kj::StringPtr asKj(const std::string& s) {
  return kj::StringPtr(s.data(), s.size());
}

std::string toLowerStd(kj::StringPtr s) {
  std::string out(s.begin(), s.size());
  for (char& c: out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  }
  return out;
}

struct Model {
  struct Group {
    std::string spelling;
    std::vector<std::string> values;
  };
  std::map<std::string, Group> groups;  // keyed by lowercase name

  void append(kj::StringPtr name, kj::StringPtr value) {
    auto key = toLowerStd(name);
    auto it = groups.find(key);
    if (it == groups.end()) {
      groups.emplace(key,
          Group{
            std::string(name.begin(), name.size()), {std::string(value.begin(), value.size())}});
    } else {
      it->second.values.emplace_back(value.begin(), value.size());
    }
  }

  void set(kj::StringPtr name, kj::StringPtr value) {
    auto key = toLowerStd(name);
    auto it = groups.find(key);
    if (it == groups.end()) {
      groups.emplace(key,
          Group{
            std::string(name.begin(), name.size()), {std::string(value.begin(), value.size())}});
    } else {
      it->second.values.clear();
      it->second.values.emplace_back(value.begin(), value.size());
    }
  }

  void erase(kj::StringPtr name) {
    groups.erase(toLowerStd(name));
  }

  bool has(kj::StringPtr name) const {
    return groups.contains(toLowerStd(name));
  }

  kj::Maybe<kj::String> get(kj::StringPtr name) const {
    auto it = groups.find(toLowerStd(name));
    if (it == groups.end()) return kj::none;
    std::string joined;
    for (size_t i = 0; i < it->second.values.size(); ++i) {
      if (i > 0) joined += ", ";
      joined += it->second.values[i];
    }
    return kj::str(asKj(joined));
  }

  std::string setCookies() const {
    auto it = groups.find("set-cookie");
    if (it == groups.end()) return "";
    std::string out;
    for (size_t i = 0; i < it->second.values.size(); ++i) {
      if (i > 0) out += '|';
      out += it->second.values[i];
    }
    return out;
  }

  std::string displayed(bool separateSetCookie) const {
    std::string out;
    for (const auto& [key, group]: groups) {
      if (separateSetCookie && key == "set-cookie") {
        for (const auto& v: group.values) {
          out.append(key).append(": ").append(v).append("\n");
        }
      } else {
        out.append(key).append(": ");
        for (size_t i = 0; i < group.values.size(); ++i) {
          if (i > 0) out += ", ";
          out += group.values[i];
        }
        out += '\n';
      }
    }
    return out;
  }

  // Adds the headers in the order and with the spelling shallowCopyTo() should: common headers by
  // CommonHeaderName ID, then the others by first-seen spelling.
  void addTo(kj::HttpHeaders& out) const {
    auto addGroup = [&](const Group& group) {
      for (const auto& v: group.values) {
        out.addPtrPtr(asKj(group.spelling), asKj(v));
      }
    };
    std::map<std::string, const Group*> uncommon;
    for (const auto& [key, group]: groups) {
      if (std::find(std::begin(COMMON_NAMES), std::end(COMMON_NAMES), asKj(key)) ==
          std::end(COMMON_NAMES)) {
        uncommon.emplace(group.spelling, &group);
      }
    }
    for (const auto& name: COMMON_NAMES) {
      auto it = groups.find(toLowerStd(name));
      if (it != groups.end()) addGroup(it->second);
    }
    for (const auto& [spelling, group]: uncommon) {
      addGroup(*group);
    }
  }
};

// Everything in `headers`, in order and with its spelling.
kj::String emitted(const kj::HttpHeaders& headers) {
  kj::Vector<kj::String> lines;
  headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    lines.add(kj::str(name, ": ", value, "\n"));
  });
  return kj::strArray(lines, "");
}

void expectEmitsModel(Headers& headers, const Model& model, const kj::HttpHeaderTable& table) {
  kj::HttpHeaders actual(table);
  headers.shallowCopyTo(actual);
  kj::HttpHeaders expected(table);
  model.addTo(expected);
  KJ_EXPECT(emitted(actual) == emitted(expected));
}

kj::String displayed(jsg::Lock& js, Headers& headers) {
  return kj::strArray( KJ_MAP(header, headers.getDisplayedHeaders(js)) {
    return kj::str(header.key, ": ", header.value, "\n");
  }, "");
}

void expectMatchesModel(jsg::Lock& js, Headers& headers, const Model& model) {
  for (const auto& name: NAMES) {
    KJ_EXPECT(headers.has(kj::str(name)) == model.has(name), name);
    KJ_EXPECT(headers.getPtr(js, name) == model.get(name), name);
  }
  for (auto id: {capnp::CommonHeaderName::CONTENT_TYPE, capnp::CommonHeaderName::ACCEPT,
         capnp::CommonHeaderName::SET_COOKIE, capnp::CommonHeaderName::COOKIE,
         capnp::CommonHeaderName::HOST, capnp::CommonHeaderName::WWW_AUTHENTICATE}) {
    auto name = [&]() -> kj::StringPtr {
      switch (id) {
        case capnp::CommonHeaderName::CONTENT_TYPE:
          return "content-type"_kj;
        case capnp::CommonHeaderName::ACCEPT:
          return "accept"_kj;
        case capnp::CommonHeaderName::SET_COOKIE:
          return "set-cookie"_kj;
        case capnp::CommonHeaderName::COOKIE:
          return "cookie"_kj;
        case capnp::CommonHeaderName::HOST:
          return "host"_kj;
        case capnp::CommonHeaderName::WWW_AUTHENTICATE:
          return "www-authenticate"_kj;
        default:
          KJ_UNREACHABLE;
      }
    }();
    KJ_EXPECT(headers.hasCommon(id) == model.has(name), name);
    KJ_EXPECT(headers.getCommon(js, id) == model.get(name), name);
  }
  KJ_EXPECT(kj::strArray(headers.getSetCookie(), "|") == asKj(model.setCookies()));
  KJ_EXPECT(displayed(js, headers) ==
      asKj(model.displayed(FeatureFlags::get(js).getHttpHeadersGetSetCookie())));
}

KJ_TEST("Compact Headers matches reference model across randomized construction and mutations") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::HttpHeaderTable::Builder builder;
    builder.add("Content-Type");
    builder.add("Accept");
    builder.add("Set-Cookie");
    builder.add("X-Indexed");
    auto table = builder.build();

    Random rng{0x6d2b79f5f00d1234ull};
    for (uint trial = 0; trial < 500; ++trial) {
      kj::HttpHeaders source(*table);
      Model model;
      uint count = trial < 400 ? rng.next(30) : (65 + rng.next(40));
      for (uint i = 0; i < count; ++i) {
        kj::String name = i < 20 || rng.next(2) == 0 ? kj::str(NAMES[rng.next(kj::size(NAMES))])
                                                     : kj::str("X-Gen-", rng.next(90));
        kj::String value = rng.next(6) == 0 ? kj::str("") : kj::str("v", trial, "-", i);
        source.add(kj::mv(name), kj::mv(value));
      }
      source.forEach([&](kj::StringPtr name, kj::StringPtr value) { model.append(name, value); });

      auto h = js.alloc<Headers>(js, source, Headers::Guard::NONE);
      expectMatchesModel(js, *h, model);

      // Copy-on-write: fork a copy, mutate original, verify copy still matches original model.
      auto copy = js.alloc<Headers>(js, *h);
      Model mutatedModel = model;

      for (uint op = 0; op < 8; ++op) {
        kj::StringPtr name = NAMES[rng.next(kj::size(NAMES))];
        kj::String val = rng.next(5) == 0 ? kj::str("") : kj::str("m", op);
        uint kind = rng.next(3);
        if (kind == 0) {
          h->set(js, kj::str(name), kj::str(val));
          mutatedModel.set(name, val);
        } else if (kind == 1) {
          h->append(js, kj::str(name), kj::str(val));
          mutatedModel.append(name, val);
        } else {
          h->delete_(kj::str(name));
          mutatedModel.erase(name);
        }
      }

      expectMatchesModel(js, *h, mutatedModel);
      expectMatchesModel(js, *copy, model);

      // Verify serialize -> deserialize round-trip preserves all reads.
      jsg::Serializer ser(js);
      h->serialize(js, ser);
      auto serialized = ser.release();
      jsg::Deserializer deser(js, serialized);
      auto restored = Headers::deserialize(js, rpc::SerializationTag::HEADERS, deser);
      expectMatchesModel(js, *restored, mutatedModel);

      expectEmitsModel(*h, mutatedModel, *table);
      expectEmitsModel(*copy, model, *table);
    }
  });
}

KJ_TEST("Compact Headers handles large header sets (>64) and repeated overwrite compaction") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto h = js.alloc<Headers>();
    Model model;

    // Insert 200 distinct headers (triggers open-addressed index).
    for (uint i = 0; i < 200; ++i) {
      auto name = kj::str("X-Large-", i);
      auto val = kj::str("val-", i);
      h->append(js, kj::str(name), kj::str(val));
      model.append(name, val);
    }
    KJ_EXPECT(displayed(js, *h) ==
        asKj(model.displayed(FeatureFlags::get(js).getHttpHeadersGetSetCookie())));

    // Repeatedly overwrite values to trigger in-place arena compaction.
    for (uint round = 0; round < 10; ++round) {
      for (uint i = 0; i < 50; ++i) {
        auto name = kj::str("x-large-", i);
        auto val = kj::str("overwritten-", round, "-", i, "-padding-to-grow-arena");
        h->set(js, kj::str(name), kj::str(val));
        model.set(name, val);
      }
    }
    // Delete half of them.
    for (uint i = 50; i < 150; ++i) {
      auto name = kj::str("X-LARGE-", i);
      h->delete_(kj::str(name));
      model.erase(name);
    }
    KJ_EXPECT(displayed(js, *h) ==
        asKj(model.displayed(FeatureFlags::get(js).getHttpHeadersGetSetCookie())));
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(h->getPtr(js, "X-Large-0")) == "overwritten-9-0-padding-to-grow-arena");
    KJ_EXPECT(!h->has(kj::str("x-large-100")));
    KJ_EXPECT(KJ_ASSERT_NONNULL(h->getPtr(js, "x-large-199")) == "val-199");
  });
}

KJ_TEST("Compact Headers matches reference model while a large header set grows and shrinks") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    // Has only KJ's built-in headers. kj::HttpHeaders keeps the order and spelling of all others.
    kj::HttpHeaderTable table;
    auto h = js.alloc<Headers>();
    Model model;
    Random rng{0x9e3779b97f4a7c15ull};

    auto randomName = [&]() {
      auto i = rng.next(300);
      if (i < kj::size(NAMES)) return kj::str(NAMES[i]);
      return kj::str(rng.next(2) == 0 ? "X-Churn-" : "x-churn-", i);
    };

    // The percentage of operations that delete. The set fills up, holds its size while names come
    // and go, empties, and fills up again, so the index is rebuilt with deleted slots in it and
    // storage is compacted while it is indexed.
    for (uint deletePercent: {5, 50, 95, 30}) {
      for (uint op = 0; op < 1000; ++op) {
        auto name = randomName();
        auto value = rng.next(6) == 0 ? kj::str() : kj::str("v", op);
        if (rng.next(100) < deletePercent) {
          h->delete_(kj::str(name));
          model.erase(name);
        } else if (rng.next(4) == 0) {
          h->append(js, kj::str(name), kj::str(value));
          model.append(name, value);
        } else {
          h->set(js, kj::str(name), kj::str(value));
          model.set(name, value);
        }
        KJ_EXPECT(h->getPtr(js, name) == model.get(name), name);
        if (op % 50 == 0) {
          expectMatchesModel(js, *h, model);
          expectEmitsModel(*h, model, table);
        }
      }
      expectMatchesModel(js, *h, model);
      expectEmitsModel(*h, model, table);
    }
  });
}

uint32_t fnv1a(uint32_t state, const std::string& bytes) {
  for (unsigned char b: bytes) state = (state ^ b) * 16777619u;
  return state;
}

// Returns 2^doublings distinct names that all have the same FNV-1a hash. Each step finds two blocks
// that take the hash from the current state to the same next state, so using either one in a name
// leaves its hash unchanged, and every step doubles the number of names.
std::vector<std::string> collidingNames(uint doublings) {
  constexpr uint32_t FNV_OFFSET_BASIS = 2166136261u;
  constexpr kj::StringPtr ALPHABET = "abcdefghijklmnopqrstuvwxyz012345"_kj;
  Random rng{0x9e3779b97f4a7c15ull};
  std::vector<std::string> names{""};
  uint32_t state = FNV_OFFSET_BASIS;
  for (uint step = 0; step < doublings; ++step) {
    std::unordered_map<uint32_t, std::string> seen;
    while (true) {
      std::string block(8, 'a');
      for (char& c: block) c = ALPHABET[rng.next(ALPHABET.size())];
      uint32_t next = fnv1a(state, block);
      auto [it, inserted] = seen.emplace(next, block);
      if (inserted || it->second == block) continue;

      std::vector<std::string> longer;
      for (const auto& name: names) {
        longer.push_back(name + block);
        longer.push_back(name + it->second);
      }
      names = kj::mv(longer);
      state = next;
      break;
    }
  }
  for (const auto& name: names) KJ_ASSERT(fnv1a(FNV_OFFSET_BASIS, name) == state);
  return names;
}

KJ_TEST("Compact Headers tells apart names with the same FNV-1a hash") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::HttpHeaderTable table;
    auto names = collidingNames(8);

    // Without and with an index.
    for (size_t count: {size_t(48), names.size()}) {
      auto h = js.alloc<Headers>();
      Model model;
      auto expectMatches = [&]() {
        for (const auto& name: names) {
          KJ_EXPECT(h->getPtr(js, asKj(name)) == model.get(asKj(name)));
          KJ_EXPECT(h->has(kj::str(asKj(name))) == model.has(asKj(name)));
        }
        expectMatchesModel(js, *h, model);
        expectEmitsModel(*h, model, table);
      };

      for (size_t i = 0; i < count; ++i) {
        auto value = kj::str("first-", i);
        h->append(js, kj::str(asKj(names[i])), kj::str(value));
        model.append(asKj(names[i]), value);
      }
      expectMatches();

      // Delete, overwrite and extend names whose entries sit among the others'. Use another
      // spelling, which has to find the same entry.
      for (size_t i = 0; i < count; ++i) {
        auto name = kj::str(asKj(names[i]));
        name.asArray()[0] = static_cast<char>(name[0] >= 'a' ? name[0] - ('a' - 'A') : name[0]);
        auto value = kj::str("second-", i);
        switch (i % 4) {
          case 0:
            h->delete_(kj::str(name));
            model.erase(name);
            break;
          case 1:
            h->set(js, kj::str(name), kj::str(value));
            model.set(name, value);
            break;
          case 2:
            h->append(js, kj::str(name), kj::str(value));
            model.append(name, value);
            break;
          default:
            break;
        }
      }
      expectMatches();

      // A copy that is changed gets its own index and leaves the original alone.
      auto copy = js.alloc<Headers>(js, *h);
      copy->set(js, kj::str(asKj(names[0])), kj::str("copy"));
      KJ_EXPECT(KJ_ASSERT_NONNULL(copy->getPtr(js, asKj(names[0]))) == "copy");
      KJ_EXPECT(copy->getPtr(js, asKj(names[1])) == model.get(asKj(names[1])));
      expectMatches();
    }
  });
}

KJ_TEST(
    "Compact Headers outlives source kj::HttpHeaders, enforces guards, and supports snapshotClone") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::HttpHeaderTable table;

    // Empty kj::HttpHeaders allocates no storage and still validates names.
    {
      kj::HttpHeaders empty(table);
      auto eh = js.alloc<Headers>(js, empty, Headers::Guard::NONE);
      KJ_EXPECT(!eh->hasCommon(capnp::CommonHeaderName::CONTENT_TYPE));
      KJ_EXPECT(eh->getSetCookie().size() == 0);
      KJ_EXPECT_THROW_MESSAGE("Invalid header name", eh->getPtr(js, "bad name"));
      KJ_EXPECT_THROW_MESSAGE("Invalid header name", eh->has(kj::str("bad name")));
    }

    kj::Maybe<jsg::Ref<Headers>> headers;
    {
      auto source = kj::heap<kj::HttpHeaders>(table);
      source->addPtr("X-Foo", kj::str("foo"));
      source->addPtr("Set-Cookie", kj::str("a=1"));
      source->addPtr("Set-Cookie", kj::str("b=2"));
      headers = js.alloc<Headers>(js, *source, Headers::Guard::REQUEST);
      source->clear();
      source->addPtr("X-Foo", kj::str("overwritten"));
    }
    auto& h = KJ_ASSERT_NONNULL(headers);
    KJ_EXPECT(KJ_ASSERT_NONNULL(h->getPtr(js, "x-foo")) == "foo");
    KJ_EXPECT(kj::strArray(h->getSetCookie(), "|") == "a=1|b=2");

    // snapshotClone() shares the immutable-until-written atomic Storage.
    auto snapshotCopy = KJ_ASSERT_NONNULL(h->snapshotClone());

    // Guarded headers stay immutable, and failed mutations leave them unchanged.
    KJ_EXPECT_THROW_MESSAGE("immutable", h->set(js, kj::str("X-Foo"), kj::str("bar")));
    KJ_EXPECT(KJ_ASSERT_NONNULL(h->getPtr(js, "x-foo")) == "foo");

    // Invalid names are rejected.
    KJ_EXPECT_THROW_MESSAGE("Invalid header name", h->getPtr(js, "bad name"));
    KJ_EXPECT_THROW_MESSAGE("Invalid header name", h->has(kj::str("bad name")));

    // Drop the original and verify the snapshot clone keeps its headers and immutable guard.
    headers = kj::none;
    auto& cloned = kj::downcast<Headers>(KJ_ASSERT_NONNULL(snapshotCopy->jsgTryGetObject()));
    KJ_EXPECT(KJ_ASSERT_NONNULL(cloned.getPtr(js, "x-foo")) == "foo");
    KJ_EXPECT(kj::strArray(cloned.getSetCookie(), "|") == "a=1|b=2");
    KJ_EXPECT_THROW_MESSAGE("immutable", cloned.set(js, kj::str("X-Foo"), kj::str("bar")));
  });
}

KJ_TEST("Copies of unwrapped Headers sharing Storage can be dropped and mutated concurrently") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::HttpHeaderTable table;
    kj::HttpHeaders source(table);
    source.addPtrPtr("X-Foo", "foo");

    auto original = js.alloc<Headers>(js, source, Headers::Guard::NONE);
    // Outlives the threads, so storage is still shared when `original` is changed.
    auto kept = js.alloc<Headers>(js, *original);
    kj::Vector<jsg::Ref<Headers>> copies;
    for (auto i KJ_UNUSED: kj::zeroTo(16)) copies.add(js.alloc<Headers>(js, *original));
    {
      kj::Vector<kj::Own<kj::Thread>> threads;
      for (auto& copy: copies) {
        threads.add(
            kj::heap<kj::Thread>([copy = kj::mv(copy)]() mutable { auto drop = kj::mv(copy); }));
      }
      for (auto i KJ_UNUSED: kj::zeroTo(64)) {
        auto more = js.alloc<Headers>(js, *original);
      }
      // Mutate original while background threads drop copies (tests CoW atomic refcount).
      original->set(js, kj::str("X-Foo"), kj::str("updated"));
    }
    KJ_EXPECT(KJ_ASSERT_NONNULL(original->getPtr(js, "x-foo")) == "updated");
    KJ_EXPECT(KJ_ASSERT_NONNULL(kept->getPtr(js, "x-foo")) == "foo");
  });
}

KJ_TEST("Copies of Headers share one storage node in a heap snapshot") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::HttpHeaderTable table;
    kj::HttpHeaders source(table);
    constexpr size_t VALUE_SIZE = 4096;
    auto big = kj::heapString(VALUE_SIZE);
    big.asArray().fill('v');
    source.addPtr("X-Big", kj::mv(big));

    auto original = js.alloc<Headers>(js, source, Headers::Guard::NONE);
    kj::Vector<jsg::Ref<Headers>> all;
    all.add(original.addRef());
    for (auto i KJ_UNUSED: kj::zeroTo(10)) all.add(js.alloc<Headers>(js, *original));
    auto& handler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<Headers>>());
    for (auto& headers: all) {
      KJ_ASSERT(handler.wrap(js, headers.addRef())->IsObject());
    }

    static const jsg::HeapSnapshotDeleter deleter;
    kj::Own<const v8::HeapSnapshot> heap(
        js.v8Isolate->GetHeapProfiler()->TakeHeapSnapshot(nullptr, nullptr, true, true), deleter);

    kj::Vector<const v8::HeapGraphNode*> nodes;
    for (int i = 0; i < heap->GetNodesCount(); i++) {
      auto node = heap->GetNode(i);
      if (kj::str(node->GetName()) == "workerd / HeadersStorage") nodes.add(node);
    }
    KJ_ASSERT(nodes.size() == 1, nodes.size());
    auto shared = nodes[0];

    size_t retainers = 0;
    for (int i = 0; i < heap->GetNodesCount(); i++) {
      auto node = heap->GetNode(i);
      for (int c = 0; c < node->GetChildrenCount(); c++) {
        if (node->GetChild(c)->GetToNode() == shared) ++retainers;
      }
    }
    KJ_EXPECT(retainers == all.size(), retainers, all.size());
  });
}

}  // namespace
}  // namespace workerd::api
