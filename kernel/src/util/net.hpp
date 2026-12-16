// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#pragma once

namespace vmb::net {

// Finds a local TCP port that can currently be bound on 127.0.0.1. The socket
// is closed again before returning; callers use this for loopback services
// such as VNC and QMP, where losing the race only means the child fails to bind
// and the launcher reports its log.
int pick_free_loopback_port(int first, int last);

}  // namespace vmb::net
