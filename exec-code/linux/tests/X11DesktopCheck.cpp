#include "../command-vnc/X11Wire.h"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {
const std::uint16_t ExpectedWidth = 3200u;
const std::uint16_t ExpectedHeight = 1080u;
const std::int16_t PointerX = 2711;
const std::int16_t PointerY = 733;

bool require(bool condition, const char* message) {
    if (!condition) std::cerr << message << '\n';
    return condition;
}
}

int main() {
    X11Wire wire;
    std::string error;
    if (!require(wire.connectCurrent(error), error.c_str())) return 1;

    std::uint16_t width = 0;
    std::uint16_t height = 0;
    if (!require(wire.getGeometry(width, height), "Could not read X11 root geometry")
        || !require(width == ExpectedWidth && height == ExpectedHeight,
            "X11 root did not expose the complete wide desktop")) return 1;

    std::vector<std::uint8_t> image;
    const std::size_t minimumImageBytes = 32u
        + static_cast<std::size_t>(ExpectedWidth) * ExpectedHeight * 4u;
    if (!require(wire.getImage(width, height, image),
            "Could not capture the complete X11 root")
        || !require(image.size() >= minimumImageBytes,
            "X11 capture omitted pixels from the wide desktop")) return 1;

    if (!require(wire.enableTestExtension(), "XTEST is unavailable in the fixture")
        || !require(wire.fakeInput(6u, 0u, wire.root(), PointerX, PointerY),
            "Could not inject a pointer into the wide desktop")) return 1;
    std::int16_t observedX = 0;
    std::int16_t observedY = 0;
    if (!require(wire.queryPointer(wire.root(), observedX, observedY),
            "Could not query the injected X11 pointer")
        || !require(observedX == PointerX && observedY == PointerY,
            "X11 capture and pointer coordinates do not share one root space")) return 1;

    std::cout << "X11 full-root capture and pointer geometry verified\n";
    return 0;
}
