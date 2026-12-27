#pragma once
#include "core/common.hpp"

namespace kilncode {
enum class Input { Line, Mail, Exit };

class Terminal {
    std::string prefix_, buffer_, draft_;
    std::vector<std::string> history_;
    size_t cursor_ = 0, position_ = 0;
    bool color_ = false;
    void draw() const;

  public:
    explicit Terminal(std::string name);
    Input next(std::string& prompt, const std::function<bool()>& tick = {});
};
} // namespace kilncode
