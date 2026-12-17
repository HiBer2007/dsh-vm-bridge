// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// Test fixture only: a shared library that exports the entry symbol but claims
// an ABI version the host must reject before calling any function pointer.

#include "vmbridge/backend_plugin.h"

namespace {

const vmb_backend_api kIncompatible = {
    999u,
    sizeof(vmb_backend_api),
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace

extern "C" VMB_BACKEND_EXPORT const vmb_backend_api* vmb_backend_entry(void) {
  return &kIncompatible;
}
