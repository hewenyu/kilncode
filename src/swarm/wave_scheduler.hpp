#pragma once
#include "core/types.hpp"

namespace kilncode {
class Corps;
class WaveScheduler {
    Corps& corps_;

  public:
    explicit WaveScheduler(Corps& corps) : corps_(corps) {}
    Result spawn(const Json& args);
};
} // namespace kilncode
