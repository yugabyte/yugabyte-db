// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

#pragma once

#include <algorithm>
#include <future>
#include <memory>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <unordered_set>

#include "yb/gutil/stl_util.h"

#include "yb/util/concepts.h"

// Implementation of std functions we want to use, but cannot until we switch to newer C++.

namespace yb {

// cmp_* code is based on examples from https://en.cppreference.com/w/cpp/utility/intcmp

template <class T, class U>
constexpr std::enable_if_t<std::is_signed<T>::value == std::is_signed<U>::value, bool> cmp_equal(
    const T& t, const U& u) noexcept {
  return t == u;
}

template <class T, class U>
constexpr std::enable_if_t<std::is_signed<T>::value && !std::is_signed<U>::value, bool> cmp_equal(
    const T& t, const U& u) noexcept {
  using UT = std::make_unsigned_t<T>;
  return t < 0 ? false : UT(t) == u;
}

template <class T, class U>
constexpr std::enable_if_t<!std::is_signed<T>::value && std::is_signed<U>::value, bool> cmp_equal(
    const T& t, const U& u) noexcept {
  using UU = std::make_unsigned_t<U>;
  return u < 0 ? false : t == UU(u);
}

template <class T, class U>
constexpr std::enable_if_t<std::is_signed<T>::value == std::is_signed<U>::value, bool> cmp_less(
    const T& t, const U& u) noexcept {
  return t < u;
}

template <class T, class U>
constexpr std::enable_if_t<std::is_signed<T>::value && !std::is_signed<U>::value, bool> cmp_less(
    const T& t, const U& u) noexcept {
  using UT = std::make_unsigned_t<T>;
  return t < 0 ? true : UT(t) < u;
}

template <class T, class U>
constexpr std::enable_if_t<!std::is_signed<T>::value && std::is_signed<U>::value, bool> cmp_less(
    const T& t, const U& u) noexcept {
  using UU = std::make_unsigned_t<U>;
  return u < 0 ? false : t < UU(u);
}

template <class T, class U>
constexpr bool cmp_not_equal(const T& t, const U& u) noexcept {
  return !::yb::cmp_equal(t, u);
}

template <class T, class U>
constexpr bool cmp_greater(const T& t, const U& u) noexcept {
  return ::yb::cmp_less(u, t);
}

template <class T, class U>
constexpr bool cmp_less_equal(const T& t, const U& u) noexcept {
  return !::yb::cmp_greater(t, u);
}

template <class Pq>
class ReverseHeapToVectorHelper {
 public:
  explicit ReverseHeapToVectorHelper(Pq& heap) : heap_(heap) {}

  template <class Container>
  operator Container() const {
    Container result;
    result.resize(heap_.size());
    size_t index = heap_.size();
    while (!heap_.empty()) {
      result[--index] = heap_.top();
      heap_.pop();
    }
    return result;
  }
 private:
  Pq& heap_;
};

template <class Pq>
ReverseHeapToVectorHelper<Pq> ReverseHeapToVector(Pq& pq) {
  return ReverseHeapToVectorHelper<Pq>(pq);
}

template <class It, class Value, class Cmp = std::less<void>>
auto binary_search_iterator(
    const It& begin, const It& end, const Value& value, const Cmp& cmp = Cmp()) {
  auto it = std::lower_bound(begin, end, value, cmp);
  return it == end || !cmp(value, *it) ? it : end;
}

template <class It, class Value, class Cmp, class Transform>
auto binary_search_iterator(
    const It& begin, const It& end, const Value& value, const Cmp& cmp,
    const Transform& transform) {
  auto it = std::lower_bound(begin, end, value, [cmp, transform](const auto& lhs, const auto& rhs) {
    return cmp(transform(lhs), rhs);
  });
  return it == end || !cmp(value, transform(*it)) ? it : end;
}

template<class T>
auto ValueAsFuture(T&& value) {
  using Tp = std::remove_cvref_t<T>;
  std::promise<Tp> promise;
  promise.set_value(std::forward<T>(value));
  return promise.get_future();
}

template <class T>
using optional_ref = std::optional<std::reference_wrapper<T>>;

template <class T, class S>
auto SharedField(std::shared_ptr<S> ptr, T* field) {
  return std::shared_ptr<T>(std::move(ptr), field);
}

template <class Container, class T>
void AddIfMissing(Container& container, T&& value) {
  if (std::ranges::find(container, value) == container.end()) {
    EmplaceIntoContainer(container, std::forward<T>(value));
  }
}

template <MoveOnlyType... Args>
[[nodiscard]] auto MakeSharedFromMoveOnly(Args&&... args) {
  if constexpr (sizeof...(Args) == 1) {
    return std::make_shared<Args...>(std::forward<Args>(args)...);
  } else {
    static_assert(sizeof...(Args) > 1);
    return std::make_shared<decltype(std::make_tuple(std::forward<Args>(args)...))>(
        std::forward<Args>(args)...);
  }
}

namespace std_util_internal {

struct TransparentPointerHash {
  using is_transparent = void;
  constexpr size_t operator()(const auto& p) const {
    auto* address = std::to_address(p);
    return std::hash<decltype(address)>{}(address);
  }
};

struct TransparentPointerKeyEqual {
  using is_transparent = void;
  bool operator()(const auto& lhs, const auto& rhs) const {
    return std::to_address(lhs) == std::to_address(rhs);
  }
};

} // namespace std_util_internal

template<typename P>
using PointerUnorderedSet = std::unordered_set<
    P, std_util_internal::TransparentPointerHash, std_util_internal::TransparentPointerKeyEqual>;

// Wraps a callback so it only executes while the weak_ptr target is alive.
// The locked shared_ptr is held for the callback's duration, preventing destruction mid-callback.
template <class Callback>
auto GuardedByWeak(std::weak_ptr<void> weak, Callback&& callback) {
  return [weak = std::move(weak), callback = std::forward<Callback>(callback)](auto&&... args) {
    auto guard = weak.lock();
    if (!guard) {
      return;
    }
    callback(std::forward<decltype(args)>(args)...);
  };
}

} // namespace yb
