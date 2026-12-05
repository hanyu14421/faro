// Faro — socket callback tag (kept out of manager.hpp to avoid a cycle).
// SPDX-License-Identifier: MIT
#pragma once

namespace faro {

class Manager;

struct SocketTag {
    Manager *mgr;
    int idx;
};

}  // namespace faro
