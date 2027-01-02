#pragma once
// Practice Punish (like Tekken 8): the part that knows nothing about the game.
// Slots, the weighted random pick, the steps of a recording, and saving / loading the recordings. punish_game.cpp feeds it
// pad frames and plays its answer on the dummy's first free frame after a block or hit. Without game addresses in here,
// it can be tested on its own.
#include <cstdint>
#include <array>
#include <vector>
#include <string>
#include <random>

namespace t7plus::punish {

constexpr int kSlotsPerKind   = 5;              // 5 normal + 5 WS (while standing / while rising)
constexpr int kSlots          = kSlotsPerKind * 2;
constexpr int kMaxFrames      = 30 * 60;        // 30 s at 60 fps
constexpr int kQuietFrames = 60;        // recording ends after 1 s without input
constexpr int kPreRollFrames = 20;      // inputs changed in the last 0.33 s of the countdown are kept (buffering on "go")
constexpr int kCountdownFrames = 3 * 60;        // "3, 2, 1"
constexpr int kMaxFrequency   = 9;              // weight 0..9: 0 = off, 1..9 = proportional
constexpr int kDefaultFrequency = 1;              // what a new recording starts with

enum class Kind : uint8_t { Normal = 0, WhileStanding = 1 };

// One frame of the dummy's input, stored facing-relative so a recording works on either side:
// bit 0..3 = U, D, F (towards opponent), B (away);  bit 4..7 = 1, 2, 3, 4 (LP, RP, LK, RK)
using Frame = uint8_t;
enum : Frame { IN_U = 1, IN_D = 2, IN_F = 4, IN_B = 8, IN_1 = 16, IN_2 = 32, IN_3 = 64, IN_4 = 128 };

struct Slot {
    std::vector<Frame> frames;    // empty = blank slot
    int frequency = kDefaultFrequency; // 0 = never; weight 1..9 (a slot alone always plays, whatever its weight)
    uint32_t firstMove = 0;       // game move id the take starts (set by the game layer; 0 = unknown)
    bool empty() const { return frames.empty(); }
};

struct Bank {
    std::array<Slot, kSlots> slots;
    static int index(Kind k, int i) { return static_cast<int>(k) * kSlotsPerKind + i; }
    Slot&       at(Kind k, int i)       { return slots[index(k, i)]; }
    const Slot& at(Kind k, int i) const { return slots[index(k, i)]; }
    // Menu left/right on a slot's number: clamps to 0..kMaxFrequency (no wrap).
    void setFrequency(int slot, int f) { if (slot >= 0 && slot < kSlots) slots[slot].frequency = f < 0 ? 0 : (f > kMaxFrequency ? kMaxFrequency : f); }

    // Weighted pick among non-empty slots of this kind with frequency > 0. -1 = nothing to play.
    int pick(Kind k, std::mt19937& rng) const;

    bool save(const std::wstring& path) const;   // small binary file, versioned
    bool load(const std::wstring& path);
};

// Recording flow for one slot:
//   Idle --start(slot)--> Countdown(3 s) --> Recording (frames buffered, max 30 s)
//   Recording --1 s without input after the last input, Start pressed, or 30 s--> Confirm { Keep | Again | Cancel }
//   (the quiet tail is cut off: the take ends on the last input)
//   Keep   -> slot.frames = take (frequency kept, set to 1 if it was a blank slot)
//   Again  -> Countdown again (take discarded, slot untouched)
//   Cancel -> take discarded, slot untouched (an existing recording is never lost by accident)
//   WS slots (start(slot, true)): Countdown -> WaitTrigger -> Recording. During WaitTrigger the game side puts the
//   CPU into the generic crouch-guard reaction and calls trigger() on its first free frame (still crouching)
//   -> the take starts exactly where a WS punish starts.
enum class RecState : uint8_t { Idle, Countdown, WaitTrigger, Recording, Confirm };
enum class ConfirmChoice : uint8_t { Keep, Again, Cancel };

class Recorder {
public:
    void start(int slot, bool waitTrigger = false, int countdownFrames = kCountdownFrames);
    void trigger();                               // WaitTrigger -> Recording (dummy free after the blocked low)
    // Call once per battle frame while not Idle. startPressed = Start/Options edge this frame.
    void tick(Frame input, bool startPressed);
    void confirm(ConfirmChoice c, Bank& bank);    // from the keep / again / cancel prompt

    RecState state() const { return state_; }
    int  slot() const { return slot_; }
    int  countdownSeconds() const { return (countdown_ + 59) / 60; }   // 3,2,1 for the on-screen text
    int  countdownFramesLeft() const { return countdown_; }
    int  countdownLength() const { return countdownLen_; }
    int  recordedFrames() const { return static_cast<int>(take_.size()); }
    int  waitedFrames() const { return waited_; }  // frames spent in WaitTrigger (game side re-does the low if it missed)
    const std::vector<Frame>& take() const { return take_; }
private:
    RecState state_ = RecState::Idle;
    int slot_ = -1, countdown_ = 0, waited_ = 0, lastInput_ = -1, countdownLen_ = kCountdownFrames;   // lastInput_: index of the last non-neutral frame
    bool waitTrigger_ = false;
    std::vector<Frame> take_, pre_;
};

// Playback of the chosen slot, one frame per battle frame, starting on the dummy's first actionable frame.
class Player {
public:
    void begin(const Slot& s) { frames_ = &s.frames; pos_ = 0; }
    bool active() const { return frames_ && pos_ < static_cast<int>(frames_->size()); }
    Frame next() { return active() ? (*frames_)[pos_++] : 0; }
    void stop() { frames_ = nullptr; pos_ = 0; }
private:
    const std::vector<Frame>* frames_ = nullptr;
    int pos_ = 0;
};

// Trim idle frames at the start of a take so frame 1 of playback = first real input
// (you can buffer during the countdown/recording; leading neutral frames would delay the punish).
void TrimToFirstAttack(std::vector<Frame>& f);
void TrimLeadingNeutral(std::vector<Frame>& f);

} // namespace t7plus::punish
