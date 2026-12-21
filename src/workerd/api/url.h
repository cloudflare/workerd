// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

#include <kj/compat/url.h>
#include <kj/refcount.h>

namespace workerd::api {

// The legacy, non-standard URL logic, over kj::Url, which the per-isolate bootstrap's URL
// implementation uses without url_standard, through LegacyUrlHandle. A URL and its searchParams
// share one LegacyUrl; a URLSearchParams made on its own has one with only a query.
//
// The href setter is the only one that reports failure. The others ignore a value they reject,
// leaving the URL unchanged.
class LegacyUrl final: public kj::Refcounted {
 public:
  LegacyUrl() = default;
  explicit LegacyUrl(kj::Url&& url);

  // Throws TypeError: "Invalid URL string.", or with a base, "Invalid base URL string." or
  // "Invalid relative URL string.".
  static kj::Rc<LegacyUrl> parse(kj::String url, kj::Maybe<kj::String> base);
  static kj::Maybe<kj::Rc<LegacyUrl>> tryParse(kj::String url, kj::Maybe<kj::String> base);

  // May throw a TypeError for a URL that kj::Url cannot stringify.
  kj::String getHref() const;
  // Returns false, leaving the URL unchanged, if `value` is not a URL.
  bool setHref(kj::String value);

  kj::String getOrigin() const;

  kj::String getProtocol() const;
  void setProtocol(kj::String value);

  kj::String getUsername() const;
  void setUsername(kj::String value);

  kj::String getPassword() const;
  void setPassword(kj::String value);

  kj::String getHost() const;
  void setHost(kj::String value);

  kj::String getHostname() const;
  void setHostname(kj::String value);

  kj::String getPort() const;
  void setPort(kj::String value);

  kj::String getPathname() const;
  void setPathname(kj::String value);

  kj::String getSearch() const;
  void setSearch(kj::String value);

  kj::String getHash() const;
  void setHash(kj::String value);

  // The query, as a URLSearchParams list.
  size_t size() const {
    return url.query.size();
  }
  void append(kj::String name, kj::String value);
  // Removes the entries named `name`, and with `value` if given.
  void delete_(kj::StringPtr name, kj::Maybe<kj::StringPtr> value);
  kj::Maybe<kj::String> get(kj::StringPtr name) const;
  kj::Array<kj::String> getAll(kj::StringPtr name) const;
  bool has(kj::StringPtr name, kj::Maybe<kj::StringPtr> value) const;
  // Sets the first entry named `name` to `value` and removes the others, or appends one.
  void set(kj::String name, kj::String value);
  // Sorts by name in UTF-16 code units, stably.
  void sort();
  kj::StringPtr nameAt(size_t index) const;
  kj::StringPtr valueAt(size_t index) const;
  // URLSearchParams.toString(): every entry as `name=value`, application/x-www-form-urlencoded.
  kj::String serialize() const;

  // A separate copy of this URL.
  kj::Rc<LegacyUrl> clone() const;
  // Replaces the query with `query` parsed as application/x-www-form-urlencoded, after one
  // leading '?', reporting the parsed entries' memory to `adjustment`.
  void assignQueryString(kj::ArrayPtr<const char> query, jsg::ExternalMemoryAdjustment& adjustment);
  // Replaces the query with the given (name, value) pairs.
  void assignQueryPairs(kj::Array<kj::Url::QueryParam> pairs);

  size_t memorySize() const;

 private:
  kj::Url url;
};

// A LegacyUrl as the per-isolate bootstrap's URL implementation holds it: the native backend of a
// URL, and of its searchParams, on the legacy path. nativeOps('url').createLegacyUrl() and its
// siblings (api/url-bootstrap.h) make one. A URL and its searchParams share one handle.
//
// The members are LegacyUrl's. Their string arguments are USVStrings.
class LegacyUrlHandle final: public jsg::Object {
 public:
  explicit LegacyUrlHandle(jsg::IsolateRc<LegacyUrl> url): url(kj::mv(url)) {}

  kj::String getHref();
  bool setHref(jsg::USVString value);
  kj::String getOrigin();
  kj::String getProtocol();
  void setProtocol(jsg::USVString value);
  kj::String getUsername();
  void setUsername(jsg::USVString value);
  kj::String getPassword();
  void setPassword(jsg::USVString value);
  kj::String getHost();
  void setHost(jsg::USVString value);
  kj::String getHostname();
  void setHostname(jsg::USVString value);
  kj::String getPort();
  void setPort(jsg::USVString value);
  kj::String getPathname();
  void setPathname(jsg::USVString value);
  kj::String getSearch();
  void setSearch(jsg::USVString value);
  kj::String getHash();
  void setHash(jsg::USVString value);

  uint32_t size();
  void append(jsg::USVString name, jsg::USVString value);
  void delete_(jsg::USVString name, jsg::Optional<jsg::USVString> value);
  kj::Maybe<kj::String> get(jsg::USVString name);
  kj::Array<kj::String> getAll(jsg::USVString name);
  bool has(jsg::USVString name, jsg::Optional<jsg::USVString> value);
  void set(jsg::USVString name, jsg::USVString value);
  void sort();
  // Throws a RangeError for an index at or past size().
  kj::String nameAt(uint32_t index);
  kj::String valueAt(uint32_t index);
  kj::String serialize();
  void assignQueryString(jsg::Lock& js, jsg::USVString query);
  // `pairs` alternates names and values.
  void assignQueryPairs(kj::Array<jsg::USVString> pairs);

  JSG_RESOURCE_TYPE(LegacyUrlHandle) {
    JSG_METHOD(getHref);
    JSG_METHOD(setHref);
    JSG_METHOD(getOrigin);
    JSG_METHOD(getProtocol);
    JSG_METHOD(setProtocol);
    JSG_METHOD(getUsername);
    JSG_METHOD(setUsername);
    JSG_METHOD(getPassword);
    JSG_METHOD(setPassword);
    JSG_METHOD(getHost);
    JSG_METHOD(setHost);
    JSG_METHOD(getHostname);
    JSG_METHOD(setHostname);
    JSG_METHOD(getPort);
    JSG_METHOD(setPort);
    JSG_METHOD(getPathname);
    JSG_METHOD(setPathname);
    JSG_METHOD(getSearch);
    JSG_METHOD(setSearch);
    JSG_METHOD(getHash);
    JSG_METHOD(setHash);

    JSG_METHOD(size);
    JSG_METHOD(append);
    JSG_METHOD_NAMED(delete, delete_);
    JSG_METHOD(get);
    JSG_METHOD(getAll);
    JSG_METHOD(has);
    JSG_METHOD(set);
    JSG_METHOD(sort);
    JSG_METHOD(nameAt);
    JSG_METHOD(valueAt);
    JSG_METHOD(serialize);
    JSG_METHOD(assignQueryString);
    JSG_METHOD(assignQueryPairs);

    // Internal plumbing type: keep it out of the generated TypeScript types.
    JSG_TS_OVERRIDE(type LegacyUrlHandle = never);
  }

  // Deep copy for workers started from a snapshot: the LegacyUrl is plain C++ data. A URL and its
  // searchParams hold this one handle, so they still share a LegacyUrl in the restored worker.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(
        kj::refcounted<LegacyUrlHandle>(jsg::IsolateRc<LegacyUrl>::unshared(url->clone())));
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackFieldWithSize("url", url->memorySize());
  }

 private:
  jsg::IsolateRc<LegacyUrl> url;
  kj::Maybe<jsg::ExternalMemoryAdjustment> externalMemoryAdjustment;
};

#define EW_URL_ISOLATE_TYPES api::LegacyUrlHandle

}  // namespace workerd::api
