// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
#pragma once

#include "agent/common.hpp"

namespace vmb::agent {

// POST /input: accepts either one InputEvent-shaped object or
// {"events":[event, ...]}. Events are validated first and then injected with
// SendInput / SetCursorPos. Supported kinds: move, click, wheel, text, key,
// combo. Unsupported keys/combos fail with 422 UNSUPPORTED_INPUT before any
// input for that request is injected.
Json perform_input(const Json& request);

}  // namespace vmb::agent
