// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include "yukiconnector.hpp"

namespace {
struct Decision {
  // Only the implicit conversion to bool is part of the visitor contract.
  operator int() const noexcept { return 1; }
  explicit operator bool() const = delete;
};

struct Visitor {
  void operator&() = delete;
  Decision operator()(const yukiihook_c_symbol_info&, const char*, const char*) const
      noexcept(!YC_TEST_THROWING) {
    return {};
  }
};
}  // namespace

void check_visitor(const yukiihook_c_image_view& view) {
  (void)yukiconnector::enumerate_image_symbols(view, Visitor{});
}
