#ifndef CONTROL_TOUCHPAD_H
#define CONTROL_TOUCHPAD_H

#include "config.h"
#include "control/emulator.h"
#include "state.h"
#include <linux/input.h>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace touchpad {
    constexpr uint16_t VENDOR_ID = 0x1234;
    constexpr uint16_t PRODUCT_ID = 0x5678;

    struct DeviceRemoved : std::runtime_error {
        DeviceRemoved() : std::runtime_error("Touchpad device removed") {}
    };

    bool isTouchpad(int fd);
    int openAndGrab(const std::string& deviceFile);
    std::vector<std::string> findTouchpads();
}

class Touchpad {
    int fd;
    Emulator& emulator;
    AtomicState& state;
    bool invertY;
    bool invertX;
    int xMin, xMax, yMin, yMax;
    int leftThreshold, rightThreshold;
    int eventX = 0;
    int eventY = 0;
    int eventTouch = 0; // 0 = none, 1 = touch, -1 = release
    bool eventDone = true;
    bool toProcess = false;
    bool toActivate = false;
    bool inLeftEdge = false;
    int startY = 0;
    bool inCapturedTouch = false;
    bool scrollTriggered = false;
    bool forwardingEnabled = true;   // false in ControlOnly: process but don't forward
    State lastState = State::Active;
    std::vector<struct input_event> frameBuffer;
    std::vector<struct input_event> sequenceBuffer;

    void initialize();
    void resetBufferingState();
    void flushBufferingState();
    void maybeForward(const struct input_event& ev);
    void processFrame();
    void scrollUp();
    void scrollDown();
    void decideFate();
public:
    Touchpad(int fd, Emulator& emulator, AtomicState& state,
             bool invertY = false, bool invertX = false);
    ~Touchpad();
    Touchpad(const Touchpad&) = delete;
    Touchpad& operator=(const Touchpad&) = delete;
    Touchpad(Touchpad&&) = delete;
    Touchpad& operator=(Touchpad&&) = delete;

    int deviceFd() const { return fd; }
    void next(); // Blocking
};

#endif
