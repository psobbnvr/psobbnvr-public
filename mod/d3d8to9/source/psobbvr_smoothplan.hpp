#pragma once
// Smooth camera ([vr] smooth_camera): which display refresh shows what.
//
// The game updates about 30 times a second, the headset refreshes at a rate
// of its own, and neither clock follows the other. Every refresh belongs to
// exactly one update, which draws a picture for it (or for a few in a row)
// with the camera placed for its moment. So the camera moves evenly in
// display time at any refresh rate, and nothing has to be held or skipped
// when the two clocks drift. The one exception: with room for exactly as many
// pictures as an update has refreshes, and a game a little slower than that,
// there is a refresh too many now and then, and it repeats a picture.
//
// Only arithmetic here, no graphics and no OpenXR; the OpenXR backend feeds
// it (psobbvr_vr_openxr.cpp). Times are in seconds.

#include <cmath>
#include <cstdint>

namespace smoothplan {

// The game's own update interval (30 a second).
constexpr double GAME_UPDATE = 1.0 / 30.0;
// Most pictures one update can hold.
constexpr int MAX_PICTURES = 4;

// The display's refreshes, numbered. Fed with every refresh the frame thread
// handles; refreshes to come follow at the period.
struct RefreshGrid {
    int64_t index = -1;   // the latest refresh handled; -1 = none yet
    double time = 0.0;    // when it is shown (display clock)
    double period = 0.0;  // measured, starting from the runtime's own figure
    // Display time minus the local clock at the moment the frame thread picks
    // a refresh's picture: a refresh can only show what was handed over by
    // its time minus this, on the local clock. The thread wakes up early by a
    // little and late by more, so this follows the early side.
    double lead = 0.0;

    // A refresh shown at `display` is being handled at `local`; `reported` =
    // the period the runtime gives. Returns how many refreshes were missed.
    // The runtime may give one refresh out twice; it keeps its number then.
    int Note(double display, double reported, double local) {
        if (reported <= 0.0)
            reported = period > 0.0 ? period : 1.0 / 90.0;
        const double off = display - local;
        if (index < 0) {
            index = 0;
            time = last_ = display;
            period = reported;
            lead = off;
            return 0;
        }
        // The runtime may report another rate for a moment (SteamVR: half of
        // it, with its dashboard up). Only one that lasts is a change.
        if (fabs(period / reported - 1.0) <= 0.02) {
            others_ = 0;
        } else if (++others_ >= 90) {
            period = reported;
            others_ = 0;
        }
        const double passed = floor((display - last_) / period + 0.5);
        if (passed < 1.0 && passed > -4.0)
            return 0;  // the same refresh once more (after a missed one)
        const int steps = passed < 1.0 ? 1 : passed > 1.0e6 ? 1000000 : (int)passed;
        last_ = display;
        index += steps;
        time += steps * period;
        const double error = display - time;
        if (fabs(error) > 0.25 * period) {
            time = display;
        } else {
            time += error / 8.0;
            period += error / (256.0 * steps);
        }
        const double change = off - lead;
        if (fabs(change) > 0.5 * period) {
            // One such refresh is a hiccup; a run of them, a new habit of
            // the runtime's.
            if (++strayed_ >= 6) {
                lead = off;
                strayed_ = 0;
            }
        } else {
            strayed_ = 0;
            lead += change * (change > 0.0 ? 0.125 : 0.015625);
        }
        return steps - 1;
    }

    // When a refresh is shown; `refresh` may lie between two.
    double TimeOf(double refresh) const {
        return time + (refresh - (double)index) * period;
    }

private:
    double last_ = 0.0;
    int strayed_ = 0;
    int others_ = 0;  // refreshes in a row with another rate reported
};

// Refreshes that share one picture, for a rate that needs more pictures per
// update than `limit`: 1 where it does not. A rate a hair over a multiple of
// the game's does not count as needing one more.
inline int Needed(double period, int divider) {
    const double pictures = GAME_UPDATE / (period * divider);
    const int n = (int)ceil(pictures - 0.02);
    return n < 1 ? 1 : n;
}
inline int Divider(double period, int limit) {
    int m = 1;
    while (m < 32 && Needed(period, m) > limit)
        m++;
    return m;
}

// Pictures to make room for. Where the pictures come out as an exact multiple
// of the game's updates (90 Hz: 3) the least drift between the two clocks
// asks for one more now and then, so there is a spare one if `limit` allows.
inline int Wanted(double period, int limit) {
    const int divider = Divider(period, limit);
    const int n = Needed(period, divider);
    const bool exact = fabs(GAME_UPDATE / (period * divider) - n) < 0.01 * n;
    return exact && n < limit ? n + 1 : n;
}

// What one update draws and which refreshes show it.
struct Plan {
    bool valid = false;
    // The refreshes it covers, both included. None (end = begin - 1) with
    // fewer pictures a second than updates: the camera passes this update's
    // part of the way between two pictures, and it need not be shown.
    int64_t begin = 0, end = 0;
    bool Empty() const { return end < begin; }
    int count = 1;  // at least 1, also when empty
    // In the order of time: the first refresh of each picture, where it
    // stands on the way from the last update's camera (0) to this one's (1),
    // and when it is first shown (between the two if it must stand in for
    // two pictures). Going by the first refresh, a picture is due at the same
    // time however many refreshes it stays, so that number can change from
    // one update to the next.
    int64_t start[MAX_PICTURES] = {};
    double fraction[MAX_PICTURES] = {1.0, 1.0, 1.0, 1.0};
    double shown[MAX_PICTURES] = {};
    // Where refresh `begin` stands on that way, and what each one adds.
    double first = 1.0, each = 0.0;
    double Way(int64_t refresh) const {
        const double way = first + (double)(refresh - begin) * each;
        return way < 0.0 ? 0.0 : way > 1.0 ? 1.0 : way;
    }
};

// The windows of display time the updates stand for, one after the other
// without a gap: during its window the camera goes from the last update's
// place to this one's. A window must not begin before its update is handed
// over, or its first refreshes have nothing to show; it should not begin much
// later either, since that is delay. The time left between the two is the
// slack.
//
// When an update is handed over varies: with the work in it, and by several
// milliseconds with the number of its pictures. Against a line of the game's
// even updates that has two parts, which are followed separately:
//   base    where the updates stand now, a median of the last few. It moves
//           when the game loses time (an update that took too long shifts all
//           later ones), and is followed quickly.
//   spread  how far beyond the base single updates come. Remembered for 20
//           seconds, and the few worst are left out: covering a lone hitch
//           would cost everyone else its delay for as long.
// The windows are led to base + spread + MARGIN in steps too small to see.
class Planner {
public:
    // Kept free on top of the spread, and how many updates of the last
    // MEMORY may come later than that: the two set delay against holds.
    static constexpr double MARGIN = 0.003;
    static constexpr int LEFT_OUT = 3;
    static constexpr int MEMORY = 600;

    struct Counts {
        int pushes = 0;        // corrections in one go for updates that were late
        double pushed = 0.0;   // their sum, seconds
        int starts = 0;        // windows laid out afresh
        int doubled = 0;       // refreshes that repeat a picture for want of one
        int slacks = 0;
        double slack_sum = 0.0, slack_least = 1.0;
    };
    Counts counts;

    double Length() const { return length_; }

    // The time to keep over the base: the worst of the memory less the
    // LEFT_OUT, each with the pictures it had, as far as they are still
    // drawn. Little is known at first; a usual figure stands in.
    double Spread() const {
        double worst[LEFT_OUT + 1];
        int kept = 0;
        const int n = beyonds_ < MEMORY ? beyonds_ : MEMORY;
        int most = planned_;
        for (int i = 0; i < (recent_ < RECENT ? recent_ : RECENT); i++)
            if (Recent(i).pictures > most)
                most = Recent(i).pictures;
        for (int i = 0; i < n; i++) {
            const int pictures = beyond_[i].pictures < most ? beyond_[i].pictures : most;
            const double v = beyond_[i].late + per_picture_ * (pictures - 1);
            int at = kept < LEFT_OUT + 1 ? kept++ : LEFT_OUT + 1;
            while (at > 0 && worst[at - 1] < v) {
                if (at < LEFT_OUT + 1)
                    worst[at] = worst[at - 1];
                at--;
            }
            if (at < LEFT_OUT + 1)
                worst[at] = v;
        }
        const double usual = per_picture_ * (most - 1) + 0.004;
        if (n >= MEMORY / 2)
            return worst[LEFT_OUT];
        const double known = n > LEFT_OUT ? worst[LEFT_OUT] : 0.0;
        return known > usual ? known : usual;
    }

    // What each picture beyond the first adds to an update.
    double PerPicture() const { return per_picture_; }

    // The update planned last was handed over at `local`, with `pictures` (0 =
    // as planned).
    void Published(const RefreshGrid& grid, double local, int pictures = 0) {
        if (!running_)
            return;
        const double handed = local + grid.lead;  // on the display clock
        const double slack = begin_ - handed;
        counts.slacks++;
        counts.slack_sum += slack;
        if (slack < counts.slack_least)
            counts.slack_least = slack;
        // Against the line the windows would be on without corrections.
        const Sample now = {made_, pictures > 0 ? pictures : planned_, handed,
                            corrected_at_begin_ - slack};
        Note(now);
        const double short_by = -slack - (corrected_ - corrected_at_begin_);
        const bool twice = short_by > 0.0 && last_short_ > 0.0;
        const bool slower = FollowPace(twice);
        // Two late ones in a row are no hitch: the game has lost time.
        const double both = short_by < last_short_ ? short_by : last_short_;
        if (slower || twice)
            pressed_until_ = made_ + PRESSED;
        if (slack < -0.035 || (slower && slack < 0.0) || both > 0.010) {
            running_ = false;  // lost anyway: laid out anew from here
            return;
        }
        const double want = Base() + Spread() + MARGIN;
        const double error = want - corrected_;
        correction_ = 0.0;
        if (twice) {
            correction_ = Clamp(both + MARGIN, 0.0, LARGE);
            counts.pushes++;
            counts.pushed += correction_;
        } else if (error > 0.0005) {
            // All at once in small steps when it is much, else gently: the
            // base wavers a little.
            correction_ = Clamp(error > MARGIN ? error : error / 8.0, 0.0, SMALL);
        } else if (error < -0.012) {
            // Far too much, after a stall or a slow spell.
            correction_ = -Clamp(-error / 2.0, 0.0, length_ / 4.0);
        } else if (error < -0.001) {
            correction_ = -Clamp(-error / 16.0, 0.0, 0.0004);
        }
        last_short_ = short_by;
    }

    // The next update's plan, made at `local`. divider = refreshes to a
    // picture; most = pictures the update can hold.
    Plan Next(const RefreshGrid& grid, int divider, int most, double local) {
        Plan plan;
        if (grid.index < 0)
            return plan;
        const double now = local + grid.lead;
        if (running_ && (end_ < now - 1.5 * grid.period || end_ > now + 4.0 * length_))
            running_ = false;  // updates went by without being handed over, or too fast
        if (!running_) {
            running_ = true;
            // On a guess of when the next update comes.
            corrected_ = Spread() + MARGIN;
            end_ = now + length_ + corrected_;
            covered_ = FirstAfter(grid, end_) - 1;
            correction_ = last_short_ = 0.0;
            recent_ = 0;
            hugged_ = stretched_ = 0.0;
            counts.starts++;
        }
        // The spare picture is for the drift between the two clocks. A game
        // that has just lost time does not get it: drawing more would hold it
        // up further.
        const int needed = Needed(grid.period, divider);
        if ((length_ > GAME_UPDATE || made_ < pressed_until_) && most > needed)
            most = needed;

        begin_ = end_;
        corrected_at_begin_ = corrected_;
        corrected_ += correction_;
        end_ = begin_ + length_ + correction_;
        correction_ = 0.0;

        // The first refresh after the last plan's, unless the grid moved.
        int64_t k = covered_ + 1;
        const double late = grid.TimeOf((double)k) - begin_;
        if (late < -0.5 * grid.period || late > (last_divider_ + 0.5) * grid.period)
            k = FirstAfter(grid, begin_);
        last_divider_ = divider;
        made_++;

        // The pictures wanted: one every `divider` refreshes, as long as
        // their first lies in the window.
        int64_t start[MAX_SLOTS + 1];
        int slots = 0;
        for (; slots < MAX_SLOTS && grid.TimeOf((double)k) <= end_; k += divider)
            start[slots++] = k;
        // A refresh that wavers about the window's end would go to and fro
        // between two updates; the end gives way by a little, bounded, so that
        // a real drift gets through. One picture more than there is room for,
        // at the very end, is left to the next window.
        if (slots == most + 1) {
            const double over = end_ - grid.TimeOf((double)start[slots - 1]) + 1.0e-6;
            if (Give(hugged_, over)) {
                Move(-over);
                k = start[--slots];
            }
        }
        // None at all takes in the next one.
        if (slots == 0) {
            const double over = grid.TimeOf((double)k) - end_ + 1.0e-6;
            if (Give(stretched_, over)) {
                Move(over);
                start[slots++] = k;
                k += divider;
            }
        }

        plan.valid = true;
        plan.begin = slots > 0 ? start[0] : k;
        plan.end = covered_ = k - 1;
        if (slots == 0) {
            planned_ = 1;
            plan.start[0] = k;
            plan.shown[0] = grid.TimeOf((double)k);
            return plan;
        }
        plan.first = (grid.TimeOf((double)plan.begin) - begin_) / (end_ - begin_);
        plan.each = grid.period / (end_ - begin_);
        plan.count = planned_ = slots < most ? slots : most;
        counts.doubled += (slots - plan.count) * divider;
        for (int i = 0; i < plan.count; i++) {
            const int a = i * slots / plan.count, b = (i + 1) * slots / plan.count;
            plan.start[i] = start[a];
            plan.shown[i] = grid.TimeOf(0.5 * (double)(start[a] + start[b - 1]));
            plan.fraction[i] =
                Clamp((plan.shown[i] - begin_) / (end_ - begin_), 0.001, 1.0);
        }
        return plan;
    }

private:
    static constexpr int MAX_SLOTS = 16;
    // The most a window is stretched: too little to show, and for updates
    // that were late.
    static constexpr double SMALL = 0.0015, LARGE = 0.008;
    // Updates without a spare picture after the game has lost time.
    static constexpr int PRESSED = 300;

    static double Clamp(double x, double lo, double hi) {
        return x < lo ? lo : x > hi ? hi : x;
    }

    static int64_t FirstAfter(const RefreshGrid& grid, double t) {
        const double at = floor((t - grid.time) / grid.period) + 1.0;
        return grid.index + (at > 1.0 ? (int64_t)at : 1);
    }

    // Whether the window's end may give way by `over`, on top of what it did
    // since it last could not.
    static bool Give(double& given, double over) {
        if (given + over > 0.0005) {
            given = 0.0;
            return false;
        }
        given += over;
        return true;
    }

    // Move the end of the window being planned, as a correction.
    void Move(double by) {
        end_ += by;
        corrected_ += by;
    }

    // When an update was handed over, and how late against the line.
    struct Sample {
        int number;    // made_
        int pictures;
        double time;   // display clock
        double late;
    };
    static constexpr int RECENT = 17;  // odd: the middle one has as many on both sides
    const Sample& Recent(int back) const { return ring_[(noted_ - 1 - back) % RECENT]; }
    // Without what the pictures beyond the first cost.
    double Plain(const Sample& s) const { return s.late - per_picture_ * (s.pictures - 1); }

    static double Median(double* v, int n) {
        for (int i = 1; i < n; i++)
            for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
                const double t = v[j];
                v[j] = v[j - 1];
                v[j - 1] = t;
            }
        return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
    }
    double MedianOf(int first, int count) const {
        double v[RECENT];
        for (int i = 0; i < count; i++)
            v[i] = Plain(Recent(first + i));
        return Median(v, count);
    }
    // The same against even updates of the present length, whatever became of
    // the windows: only differences mean something.
    double PaceOf(int first, int count) const {
        double v[RECENT];
        for (int i = 0; i < count; i++) {
            const Sample& s = Recent(first + i);
            v[i] = s.time - s.number * length_ - per_picture_ * (s.pictures - 1);
        }
        return Median(v, count);
    }

    void Note(const Sample& now) {
        // What a picture more costs: from neighbours with different numbers.
        if (recent_ > 0 && Recent(0).pictures != now.pictures &&
            now.number == Recent(0).number + 1) {
            cost_[costs_++ % COSTS] =
                (now.late - Recent(0).late) / (now.pictures - Recent(0).pictures);
            double v[COSTS];
            const int n = costs_ < COSTS ? costs_ : COSTS;
            for (int i = 0; i < n; i++)
                v[i] = cost_[i];
            if (n >= 5)
                per_picture_ = Clamp(Median(v, n), 0.0, 0.015);
        }
        ring_[noted_++ % RECENT] = now;
        recent_++;
        paced_++;
        // How far one stood out is known once as many came after it as before:
        // a lasting shift then counts for the base and not for the spread.
        if (recent_ >= RECENT) {
            const Sample& middle = Recent(RECENT / 2);
            const Beyond b = {(float)(Plain(middle) - MedianOf(0, RECENT)), middle.pictures};
            beyond_[beyonds_++ % MEMORY] = b;
        }
    }

    // The median of the last nine; when the last three are clearly later, the
    // game has just lost time and they count.
    double Base() const {
        const int n = recent_ < 9 ? recent_ : 9;
        if (n < 3)
            return n > 0 ? MedianOf(0, n) : 0.0;
        const double usual = MedianOf(0, n), last = MedianOf(0, 3);
        return last > usual + 0.002 ? last : usual;
    }

    // The game's own length is the rule, and its limiter allows no shorter
    // one. A longer one only when the updates fall behind the line steadily,
    // which neither a hitch nor a single loss of time does: by a lot in two
    // pairs one after the other; by less in three pairs when the last two
    // updates were late (`late`), or in three medians. True when the game has
    // become slower.
    bool FollowPace(bool late) {
        double by = 0.0;  // per update
        if (paced_ >= 5) {
            const double before = (PaceOf(2, 1) - PaceOf(4, 1)) / 2.0;
            const double last = (PaceOf(0, 1) - PaceOf(2, 1)) / 2.0;
            if ((before > 0.003 && last > 0.003 && last < 0.020) ||
                (before < -0.003 && last < -0.003))
                by = last;
        }
        if (by == 0.0 && late && paced_ >= 6) {
            const double a = PaceOf(4, 2), b = PaceOf(2, 2), c = PaceOf(0, 2);
            if (b - a > 0.004 && c - b > 0.004)
                by = (c - a) / 4.0;
        }
        if (by == 0.0 && paced_ >= 9) {
            const double a = PaceOf(6, 3), b = PaceOf(3, 3), c = PaceOf(0, 3);
            if ((b - a > 0.004 && c - b > 0.004) || (b - a < -0.004 && c - b < -0.004))
                by = (c - a) / 6.0;
        }
        if (by == 0.0 && length_ > GAME_UPDATE && paced_ >= RECENT)
            SetLength(length_ + 0.1 * (PaceOf(0, 5) - PaceOf(12, 5)) / 12.0);
        if (by == 0.0 || (by < 0.0 && length_ <= GAME_UPDATE))
            return false;
        const double length = length_ + by;
        SetLength(fabs(length - GAME_UPDATE) < 0.001 ? GAME_UPDATE : length);
        recent_ = paced_ = 1;  // the line has another slope from here
        return by > 0.0;
    }
    void SetLength(double length) { length_ = Clamp(length, GAME_UPDATE, 0.060); }

    struct Beyond {
        float late;
        int pictures;
    };
    static constexpr int COSTS = 31;

    bool running_ = false;
    double length_ = GAME_UPDATE;
    double begin_ = 0.0, end_ = 0.0;  // the window planned last (display clock)
    int64_t covered_ = 0;             // the last refresh planned for
    double correction_ = 0.0;         // for the next window's end
    double corrected_ = 0.0;          // all since the layout, in end_
    double corrected_at_begin_ = 0.0;  // those in begin_
    double hugged_ = 0.0, stretched_ = 0.0;  // Give
    int last_divider_ = 1;
    int made_ = 0;  // plans
    double last_short_ = 0.0;  // by how much the last update was late
    int planned_ = 1;          // pictures in the last plan
    int pressed_until_ = 0;    // made_ up to which the game counts as pressed
    Sample ring_[RECENT] = {};
    int noted_ = 0;
    int recent_ = 0;  // those since the windows were laid out ...
    int paced_ = 0;   // ... and since the last change of pace, which ends both
    Beyond beyond_[MEMORY] = {};
    int beyonds_ = 0;
    double cost_[COSTS] = {};
    int costs_ = 0;
    double per_picture_ = 0.006;
};

// Fewer pictures where drawing them takes too long.
//
// The game has 33.3 ms for an update and never makes up for a longer one: it
// runs in slow motion instead. An update's work is a part of its own and as
// much again for each further picture, times a share that hardly depends on
// the place. So from any update's work the work with another number of
// pictures follows, and with it the most pictures a second that fit.
//
// Down at once, to what fits; up one step at a time and only after a calm
// while, longer each time the step up did not last.
class Governor {
public:
    // Work per update, seconds. More than DOWN on average or DOWN_WORST with
    // the most pictures an update has: too much. A step up must stay below
    // the other two. They are close to the first: with less to do the card
    // lowers its clock, so the work with more pictures comes out too high,
    // and a step up that fails costs no speed, only a longer wait for the
    // next. (An update's own work varies by a few ms, and the wait for the
    // window's Present comes on top.)
    static constexpr double DOWN = 0.0270, DOWN_WORST = 0.0315;
    static constexpr double UP = 0.0262, UP_WORST = 0.0300;
    // Updates of calm before a step up, at first and at most, and how long
    // that step must last to count as good.
    static constexpr int CALM = 90, CALM_MOST = 900, LASTED = 450;

    struct Level {
        int divider = 1;  // refreshes to a picture
        int most = 1;     // pictures the longest update has
        double average = 1.0;
    };

    // The steps for this refresh rate, most pictures first: every refresh,
    // every second, ... down to one picture for each update.
    void SetRate(double period, int limit) {
        if (limit == limit_ && fabs(period / period_ - 1.0) < 0.01)
            return;
        period_ = period;
        limit_ = limit;
        levels_ = level_ = 0;
        for (int m = Divider(period, limit);
             levels_ < MAX_LEVELS - 1 && (levels_ == 0 || period * m < GAME_UPDATE * 1.02);
             m++) {
            Level& l = level[levels_++];
            l.divider = m;
            l.most = Needed(period, m) < limit ? Needed(period, m) : limit;
            l.average = GAME_UPDATE / (period * m);
            if (l.average < 1.0)
                l.average = 1.0;
        }
        const Level last = level[levels_ - 1];
        if (last.most > 1) {
            level[levels_] = last;
            level[levels_].most = 1;
            level[levels_++].average = 1.0;
        }
        samples_ = calm_ = 0;
        wait_ = CALM;
        since_up_ = LASTED;
    }

    const Level& Now() const { return level[level_]; }
    int Index() const { return level_; }
    int Count() const { return levels_; }
    // An update's work with one picture, and each further one's part of it.
    double Base() const { return base_; }
    double Share() const { return share_; }

    // The work of the update just drawn with `pictures`. True when the
    // number of pictures a second changes.
    bool Note(double work, int pictures) {
        if (levels_ == 0 || work <= 0.0 || pictures < 1)
            return false;
        if (last_pictures_ > 0 && last_pictures_ != pictures)
            LearnShare(work, pictures);
        last_work_ = work;
        last_pictures_ = pictures;
        ring_[noted_++ % RECENT] = work / (1.0 + share_ * (pictures - 1));
        samples_++;
        if (since_up_ < LASTED && ++since_up_ == LASTED)
            wait_ = CALM;  // the last step up was right
        if (samples_ < QUICK)
            return false;
        const double quick = MedianOf(QUICK);
        base_ = MedianOf(samples_ < RECENT ? samples_ : RECENT);

        // Three of five updates over the game's own time cost speed now;
        // anything less may be a hitch, and the longer median decides.
        const bool lost = At(quick, Now()) > GAME_UPDATE;
        if (level_ + 1 < levels_ && (lost || (samples_ >= RECENT && !Fits(base_, Now(), DOWN, DOWN_WORST)))) {
            const double base = lost && quick > base_ ? quick : base_;
            do
                level_++;
            while (level_ + 1 < levels_ && !Fits(base, Now(), DOWN, DOWN_WORST));
            if (since_up_ < LASTED)
                wait_ = 2 * wait_ < CALM_MOST ? 2 * wait_ : CALM_MOST;
            since_up_ = LASTED;
            failed_ = base;
            samples_ = calm_ = 0;
            return true;
        }
        if (level_ == 0 || samples_ < RECENT)
            return false;
        // A much lighter place need not wait for the last one's sake.
        if (base_ < 0.7 * failed_)
            wait_ = CALM;
        calm_ = Fits(base_, level[level_ - 1], UP, UP_WORST) ? calm_ + 1 : 0;
        if (calm_ < wait_)
            return false;
        level_--;
        samples_ = calm_ = since_up_ = 0;
        return true;
    }

private:
    static constexpr int MAX_LEVELS = 12, QUICK = 5, RECENT = 9, SHARES = 15;

    double At(double base, const Level& l) const {
        return base * (1.0 + share_ * (l.average - 1.0));
    }
    bool Fits(double base, const Level& l, double average, double worst) const {
        return At(base, l) < average && base * (1.0 + share_ * (l.most - 1)) < worst;
    }

    double MedianOf(int n) const {
        double v[RECENT];
        for (int i = 0; i < n; i++) {
            const double x = ring_[(noted_ - 1 - i) % RECENT];
            int at = i;
            for (; at > 0 && v[at - 1] > x; at--)
                v[at] = v[at - 1];
            v[at] = x;
        }
        return v[n / 2];
    }

    // Two updates in a row with different numbers of pictures show the
    // same place, so the difference is the pictures'.
    void LearnShare(double work, int pictures) {
        const double below = (pictures - 1) * last_work_ - (last_pictures_ - 1) * work;
        const double share = (work - last_work_) / below;
        if (!(share > 0.0 && share < 3.0))
            return;  // a hitch in one of them
        shares_[learned_++ % SHARES] = share;
        const int n = learned_ < SHARES ? learned_ : SHARES;
        if (n < 5)
            return;
        double v[SHARES];
        for (int i = 0; i < n; i++) {
            int at = i;
            for (; at > 0 && v[at - 1] > shares_[i]; at--)
                v[at] = v[at - 1];
            v[at] = shares_[i];
        }
        const double middle = v[n / 2];
        share_ = middle < 0.3 ? 0.3 : middle > 1.2 ? 1.2 : middle;
    }

    Level level[MAX_LEVELS];
    int levels_ = 0, level_ = 0;
    double period_ = 1.0;
    int limit_ = 0;
    double ring_[RECENT] = {};  // work as if with one picture
    int noted_ = 0;
    int samples_ = 0;  // since the last step
    double base_ = 0.0;
    double share_ = 0.8;
    double shares_[SHARES] = {};
    int learned_ = 0;
    double last_work_ = 0.0;
    int last_pictures_ = 0;
    int calm_ = 0, wait_ = CALM;
    int since_up_ = LASTED;
    double failed_ = 0.0;  // the base at the last step down
};

}  // namespace smoothplan
