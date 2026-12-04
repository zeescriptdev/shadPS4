#pragma once

#include <cstdint>

namespace Input::SwitchRawSticks {

struct Sample {
    bool active;
    std::uint8_t lx, ly, rx, ry;
};

std::uint8_t MapAxis(std::uint16_t raw, bool invert);
void Start();
void Stop();
Sample Get();

} // namespace Input::SwitchRawSticks
