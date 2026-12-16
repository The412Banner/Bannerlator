#pragma once

// When the next tick of a display link is due, given what is known of the panel's refreshes.
//
// CVDisplayLink was a free timer at the rate the game was told (60.00 Hz), started at an arbitrary moment. The
// panel of the test phone refreshes every 8.279 ms, so two refreshes are 16.558 ms: a game that presents on the
// link's ticks (Unity's player does: the link's thread commits the frame's present) drifted against the panel by
// 0.109 ms a frame and slipped one whole refresh about every 1.3 s. Hollow Knight Silksong, 0.3.67, log 180610: of
// about 210 frames timed on screen in 10 s, 40-70 stayed for one refresh, 60-115 for two, 33-58 for three.
//
// The tick now falls on a refresh of the panel: every Nth one, N being the whole number of refreshes nearest to the
// period the game was told, as long as N refreshes are within kMaxMismatch of that period (60 Hz told on a 120.8 Hz
// panel: N = 2; told 60 on a 90 Hz panel: no N fits, the timer stays free). Refresh times come from the system
// (the Android Choreographer); with none, or with stale ones, the timer is free as before. A panel slower than the rate
// the game was told (told 120, the phone went down to 60 to save power) gives one tick per refresh, as a Mac whose
// display changes its rate does.
//
// Header-only and free of Android: tests/test_darwin/vsync_pacer_test.cpp runs it on the PC.

#include <cstdint>

namespace machlator::frameworks::vsync {

// The panel as last seen: the time of a refresh and the interval between refreshes (both ns, CLOCK_MONOTONIC);
// period_ns 0 = not known.
struct Panel {
    int64_t refresh_ns = 0;
    int64_t period_ns = 0;
};

struct Tick {
    int64_t at_ns = 0;      // when the tick is due
    int64_t period_ns = 0;  // the interval the game is told for this tick
    int refreshes = 0;      // N: the tick is on every Nth refresh; 0 = free timer
};

constexpr int64_t kStaleNs = 250'000'000;  // no refresh seen for this long: the panel is not followed
constexpr int kMaxMismatchPct = 6;         // N refreshes may differ from the told period by this much

// How many refreshes of vp_ns make up `period_ns`, 0 when no whole number comes within max_pct of it.
inline int64_t whole_refreshes(int64_t period_ns, int64_t vp_ns, int max_pct) {
    if (vp_ns <= 0 || period_ns <= 0) return 0;
    const int64_t n = (period_ns + vp_ns / 2) / vp_ns;
    const int64_t diff = n * vp_ns > period_ns ? n * vp_ns - period_ns : period_ns - n * vp_ns;
    return n >= 1 && diff * 100 <= period_ns * max_pct ? n : 0;
}

// The frame period of a frame rate limit (60 fps = 16.667 ms) as whole refreshes of the panel (2 x 8.279 = 16.558 ms)
// when that is within kMaxLimitMismatchPct: otherwise the frames drift against the refreshes and one is shown a
// refresh late every second or so. vp_ns 0 = not known.
constexpr int kMaxLimitMismatchPct = 3;
inline int64_t limit_period(int64_t period_ns, int64_t vp_ns) {
    const int64_t n = whole_refreshes(period_ns, vp_ns, kMaxLimitMismatchPct);
    return n > 0 ? n * vp_ns : period_ns;
}

// The frame rate limit's grid: when the frame that arrives at now_ns may go on. prev_ns = the same moment of the frame
// before (0 = none yet). The answer is in the past for a late frame, which goes on at once.
// A late frame leaves the grid where it is, so the frames after it make its delay up and a limit of 60 gives 60 a
// second. Up to 0.3.73 every late frame moved the grid and its delay was lost for good: a game that has about 60 of its
// own, some of them late, got 58 with the limit at 60 (Silksong, 2026-12-13). make_up_ns: how much of a delay can be
// made up; one frame's worth, so that a slow stretch is not followed by a run of hurried frames. 0 = none, as before:
// a frame generator's two drawables per game frame have to keep their distance.
inline int64_t limit_slot(int64_t prev_ns, int64_t period_ns, int64_t now_ns, int64_t make_up_ns) {
    if (prev_ns <= 0) return now_ns;
    const int64_t next = prev_ns + period_ns;
    return next < now_ns - make_up_ns ? now_ns - make_up_ns : next;
}

// How far apart a repeating NSTimer fires.
// interval_ns: what the game asked for; 0 (on a Mac: 0.1 ms) says "as often as possible", the usual way to drive a game's
// frames from the main run loop. told_ns: the screen's refresh period the game was told, panel_ns: the panel's own one
// (0 = not known). hold_ns: the period frames are held to (a frame rate limit; 0 = none), for the timer that starts the
// game's frames (`frames`).
// "As often as possible" is once per refresh: more frames than that are never seen and only heat the phone. Up to 0.3.75
// it was 16 ms, so Unity's player, whose frames start from such a timer, never drew more than 62.5 frames a second on a
// 120 Hz panel with the GPU idle 91 % of the time (Silksong, log 212346).
constexpr int64_t kFastestTimerNs = 100'000;
inline int64_t timer_period(int64_t interval_ns, bool frames, int64_t told_ns, int64_t panel_ns, int64_t hold_ns) {
    const bool fastest = interval_ns <= kFastestTimerNs;
    if (!fastest && !frames) return interval_ns;
    int64_t p = fastest ? (told_ns > panel_ns ? told_ns : panel_ns) : interval_ns;
    if (frames && hold_ns > p) p = hold_ns;
    if (p < kFastestTimerNs) p = kFastestTimerNs;
    return limit_period(p, panel_ns);  // 60 a second = every second refresh, not 0.1 ms more than that
}

// When a held frame is shown, for a game whose frames are started by a timer at the same period (timer_period above).
// The frames get ready a little earlier or later each time; shown at once, every fifth one or so would stay for one
// refresh too few or too many. So the grid is as late as the latest frames need: a frame that comes after its moment
// moves the grid, and when all of the last kWindow frames waited for whole refreshes the grid goes back by as many.
// A model of it (limits of 60 and 30 on a 120.8 Hz panel, frame times that vary by 1-4 ms): 94-100 % of the frames stay
// for the same number of refreshes, against 53-93 % when they are shown at once.
class ShownGrid {
public:
    int64_t slot(int64_t now_ns, int64_t period_ns, int64_t refresh_ns) {
        const int64_t diff = period_ns > period_ ? period_ns - period_ : period_ - period_ns;
        if (last_ == 0 || diff * 50 > period_ns || now_ns - last_ > 4 * period_ns) {  // the first one, a new limit, a pause
            period_ = period_ns;
            frames_ = 0;
            return last_ = now_ns;
        }
        const int64_t at = limit_slot(last_, period_ns, now_ns, 0);
        last_ = at;
        const int64_t held = at - now_ns;
        least_held_ = frames_ == 0 || held < least_held_ ? held : least_held_;
        if (++frames_ >= kWindow) {
            frames_ = 0;
            const int64_t step = refresh_ns > 0 ? refresh_ns : period_ns / 4;
            last_ -= (least_held_ + step / 4) / step * step;
        }
        return at;
    }
    void reset() { last_ = period_ = 0; }

private:
    static constexpr int kWindow = 64;
    int64_t last_ = 0, period_ = 0, least_held_ = 0;
    int frames_ = 0;
};

// last_ns: the previous tick (0 = none yet). nominal_ns: the period the game was told. now_ns: the present moment.
inline Tick next_tick(int64_t last_ns, int64_t nominal_ns, const Panel& panel, int64_t now_ns) {
    Tick t;
    auto free_timer = [&] {
        t.period_ns = nominal_ns;
        t.refreshes = 0;
        t.at_ns = last_ns > 0 ? last_ns + nominal_ns : now_ns + nominal_ns;
        if (t.at_ns <= now_ns) t.at_ns = now_ns + nominal_ns;  // far behind: start again from now
        return t;
    };
    if (nominal_ns <= 0) return t;
    const int64_t vp = panel.period_ns;
    if (vp < 2'000'000 || vp > 100'000'000 || now_ns - panel.refresh_ns > kStaleNs || panel.refresh_ns <= 0) {
        return free_timer();
    }
    const int64_t n = vp > nominal_ns ? 1 : whole_refreshes(nominal_ns, vp, kMaxMismatchPct);
    if (n < 1) return free_timer();
    const int64_t locked = n * vp;
    // One locked period after the previous tick, moved onto the nearest refresh of the panel.
    const int64_t target = last_ns > 0 ? last_ns + locked : now_ns + vp;
    const int64_t d = target - panel.refresh_ns;
    const int64_t k = d >= 0 ? (d + vp / 2) / vp : -((-d + vp / 2) / vp);
    int64_t at = panel.refresh_ns + k * vp;
    // Never closer to the previous tick than half a period (the refresh time moved a little between two calls),
    // and never in the past: whole periods are skipped then, so that the tick stays on the same refreshes.
    if (last_ns > 0) {
        while (at < last_ns + locked / 2) at += vp;
    }
    if (at <= now_ns) at += ((now_ns - at) / locked + 1) * locked;
    t.at_ns = at;
    t.period_ns = locked;
    t.refreshes = static_cast<int>(n);
    return t;
}

// The interval between refreshes from the times of the system's frame callbacks. A callback can come one or more
// refreshes after the one before it (the thread was late, or the system thinned them); the estimate follows the
// shortest steady interval and starts over when the panel changes its rate.
class PeriodEstimator {
public:
    // Returns the estimate after this refresh time (0 while unknown).
    int64_t on_refresh(int64_t refresh_ns) {
        const int64_t prev = last_ns_;
        last_ns_ = refresh_ns;
        if (prev <= 0) return period_ns_;
        const int64_t d = refresh_ns - prev;
        if (d < 2'000'000 || d > 100'000'000) return period_ns_;  // a pause, or two callbacks for one refresh
        if (period_ns_ == 0) {
            period_ns_ = d;
            odd_ = 0;
            return period_ns_;
        }
        // d as a whole number of the current period?
        const int64_t m = (d + period_ns_ / 2) / period_ns_;
        const int64_t unit = m > 0 ? d / m : d;
        const int64_t off = unit > period_ns_ ? unit - period_ns_ : period_ns_ - unit;
        if (m >= 1 && off * 50 < period_ns_) {  // within 2 %: the same rate; smooth the estimate
            period_ns_ += (unit - period_ns_) / 8;
            odd_ = 0;
        } else if (++odd_ >= 6) {  // six intervals in a row that do not fit: another rate
            period_ns_ = d;
            odd_ = 0;
        }
        return period_ns_;
    }
    int64_t period_ns() const { return period_ns_; }

private:
    int64_t last_ns_ = 0;
    int64_t period_ns_ = 0;
    int odd_ = 0;
};

}  // namespace machlator::frameworks::vsync
