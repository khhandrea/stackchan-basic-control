// Countdown timer, optionally shown full screen (over the face, under a modal).
// Methods: timer.get, timer.start, timer.pause, timer.resume, timer.stop. Event: timer.done.
#pragma once

#include <cstdint>

#include "gfx.h"

namespace timer {

void registerMethods();
void start();

// True while a timer (running or paused) is shown; idle then keeps the screen lit.
bool shown();

// Display task, once per frame. Returns true if the timer is drawn; it covers the whole screen.
bool update(int64_t now_ms);
void render(const gfx::Band& b);

}  // namespace timer
