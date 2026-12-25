#include "timer.h"

#include <cmath>
#include <cstdio>

#include "esp_timer.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "idle.h"
#include "lcd.h"
#include "poller.h"
#include "rpc.h"

namespace timer {
namespace {

enum class Phase { Idle, Running, Paused, Done };
constexpr const char* kPhaseNames[] = {"idle", "running", "paused", "done"};

constexpr int kMaxSeconds = 99 * 60 + 59;  // largest MM:SS value

struct State {
    Phase phase = Phase::Idle;
    uint32_t id = 0;  // +1 per timer.start; 0 = none since boot
    int duration_s = 0;
    bool display = false;
    int64_t end_ms = 0;   // while running
    int64_t left_ms = 0;  // while paused
};

SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
State state;  // guarded by mutex

// Display task only
float elapsed_angle = 0;  // radians, clockwise from the top
char text[8] = "";

constexpr float kCx = lcd::kWidth / 2.0f, kCy = lcd::kHeight / 2.0f;
constexpr float kOuter = 110, kInner = 98;
constexpr int kTextScale = 4;
constexpr float kTwoPi = 6.2831853f;
constexpr uint16_t kBg = gfx::rgb(0, 0, 0);
constexpr uint16_t kFg = gfx::rgb(255, 255, 255);

int64_t nowMs() {
    return esp_timer_get_time() / 1000;
}

int64_t leftMs(const State& s, int64_t now) {
    if (s.phase == Phase::Running) return s.end_ms > now ? s.end_ms - now : 0;
    if (s.phase == Phase::Paused) return s.left_ms;
    return 0;
}

bool visible(const State& s) {
    return s.display && (s.phase == Phase::Running || s.phase == Phase::Paused);
}

State snapshot() {
    xSemaphoreTake(mutex, portMAX_DELAY);
    State s = state;
    xSemaphoreGive(mutex);
    return s;
}

void tick() {
    xSemaphoreTake(mutex, portMAX_DELAY);
    bool done = state.phase == Phase::Running && nowMs() >= state.end_ms;
    if (done) state.phase = Phase::Done;
    State s = state;
    xSemaphoreGive(mutex);
    if (!done) return;
    idle::activity();  // outside the mutex: idle calls shown() with its own mutex held
    cJSON* f = cJSON_CreateObject();
    cJSON_AddNumberToObject(f, "id", s.id);
    cJSON_AddNumberToObject(f, "duration_s", s.duration_s);
    events::emit("timer.done", f);
}

// ---- methods ----

cJSON* toJson(const State& s) {
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "state", kPhaseNames[static_cast<int>(s.phase)]);
    cJSON_AddNumberToObject(obj, "id", s.id);
    cJSON_AddNumberToObject(obj, "duration_s", s.duration_s);
    cJSON_AddNumberToObject(obj, "remaining_ms", static_cast<double>(leftMs(s, nowMs())));
    cJSON_AddBoolToObject(obj, "display", s.display);
    return obj;
}

cJSON* get(const cJSON*, rpc::Error*) {
    return toJson(snapshot());
}

cJSON* startTimer(const cJSON* params, rpc::Error* err) {
    int duration = 0;
    bool display = true;
    if (!rpc::getInt(params, "duration_s", 1, kMaxSeconds, &duration, err)) return nullptr;
    if (!rpc::getOptBool(params, "display", &display, err)) return nullptr;
    xSemaphoreTake(mutex, portMAX_DELAY);
    state.phase = Phase::Running;
    state.id++;
    state.duration_s = duration;
    state.display = display;
    state.end_ms = nowMs() + duration * 1000LL;
    State s = state;
    xSemaphoreGive(mutex);
    return toJson(s);
}

cJSON* pause(const cJSON*, rpc::Error* err) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t left = leftMs(state, nowMs());
    bool ok = state.phase == Phase::Running && left > 0;  // at 0 the next tick finishes it
    if (ok) {
        state.left_ms = left;
        state.phase = Phase::Paused;
    }
    State s = state;
    xSemaphoreGive(mutex);
    if (!ok) return rpc::fail(err, rpc::kNotAvailable, "timer not running");
    return toJson(s);
}

cJSON* resume(const cJSON*, rpc::Error* err) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    bool ok = state.phase == Phase::Paused;
    if (ok) {
        state.end_ms = nowMs() + state.left_ms;
        state.phase = Phase::Running;
    }
    State s = state;
    xSemaphoreGive(mutex);
    if (!ok) return rpc::fail(err, rpc::kNotAvailable, "timer not paused");
    return toJson(s);
}

cJSON* stop(const cJSON*, rpc::Error*) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    state.phase = Phase::Idle;
    State s = state;
    xSemaphoreGive(mutex);
    return toJson(s);
}

const rpc::Method kMethods[] = {
    {"timer.get", get, nullptr},       {"timer.start", startTimer, nullptr}, {"timer.pause", pause, nullptr},
    {"timer.resume", resume, nullptr}, {"timer.stop", stop, nullptr},
};

}  // namespace

void registerMethods() {
    rpc::registerMethods(kMethods, sizeof(kMethods) / sizeof(kMethods[0]));
}

void start() {
    poller::add("timer", tick, 20);
}

bool shown() {
    return visible(snapshot());
}

bool update(int64_t now_ms) {
    State s = snapshot();
    if (!visible(s)) return false;
    int64_t left = leftMs(s, now_ms);
    int64_t total = s.duration_s * 1000LL;
    if (left > total) left = total;  // now_ms may be slightly older than the start time
    int seconds = static_cast<int>((left + 999) / 1000);
    snprintf(text, sizeof(text), "%02d:%02d", seconds / 60 % 100, seconds % 60);
    elapsed_angle = kTwoPi * static_cast<float>(total - left) / static_cast<float>(total);
    return true;
}

void render(const gfx::Band& b) {
    gfx::fill(b, kBg);
    gfx::fillRingFrom(b, kCx, kCy, kOuter, kInner, elapsed_angle, kFg);
    gfx::drawTextScaled(b, (lcd::kWidth - gfx::textWidth(text) * kTextScale) / 2,
                        (lcd::kHeight - gfx::kFontHeight * kTextScale) / 2, text, kTextScale, kFg);
}

}  // namespace timer
