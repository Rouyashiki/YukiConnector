// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <cassert>
#include <cerrno>
#include <initializer_list>

#include "internal.hpp"
#include "yukiconnector.hpp"

int main() {
  namespace yc = yukiconnector;
  using yc::internal::set_ihook_error;
  static_assert(noexcept(set_ihook_error(nullptr, YUKIIHOOK_C_OUT_OF_MEMORY)));
  assert(set_ihook_error(nullptr, YUKIIHOOK_C_OUT_OF_MEMORY) == YUKICONNECTOR_C_OUT_OF_MEMORY);

  // Distinct raw errors can share the same normalized status.
  yukiconnector_c_error_info info{};
  for (const auto code : {YUKIIHOOK_C_OUT_OF_MEMORY, YUKIIHOOK_C_INSUFFICIENT_CAPACITY}) {
    info.sys_errno = EIO;
    const auto status = set_ihook_error(&info, code, YUKIIHOOK_C_STAGE_VALIDATE);
    assert(status == YUKICONNECTOR_C_OUT_OF_MEMORY && info.status == status);
    assert(info.struct_size == sizeof(info) && info.source == YUKICONNECTOR_C_SOURCE_IHOOK);
    assert(info.raw_code == code && info.sys_errno == 0 &&
           info.stage == YUKIIHOOK_C_STAGE_VALIDATE);

    const auto error = yc::ErrorInfo::from_c(info);
    assert(!error.ok() && error.status == yc::Status::kOutOfMemory);
    assert(error.source == yc::ErrorSource::kIhook && error.raw_code == code);
    assert(error.sys_errno == 0 && error.stage == YUKIIHOOK_C_STAGE_VALIDATE);
  }

  assert(set_ihook_error(&info, YUKIIHOOK_C_SUCCESS) == YUKICONNECTOR_C_OK);
  const auto success = yc::ErrorInfo::from_c(info);
  assert(success.ok() && success.source == yc::ErrorSource::kNone);
  assert(success.raw_code == YUKIIHOOK_C_SUCCESS && success.sys_errno == 0 && success.stage == 0U);
}
