// Practice Punish, the part without game addresses. See punish_core.h.
#include "punish_core.h"
#include <cstdio>
#include <cstring>
#include <cctype>

namespace t7plus::punish {

int Bank::pick(Kind k, std::mt19937& rng) const {
    int total = 0;
    for (int i = 0; i < kSlotsPerKind; ++i) {
        const Slot& s = at(k, i);
        if (!s.empty() && s.frequency > 0) total += s.frequency;
    }
    if (total <= 0) return -1;
    int r = std::uniform_int_distribution<int>(0, total - 1)(rng);
    for (int i = 0; i < kSlotsPerKind; ++i) {
        const Slot& s = at(k, i);
        if (s.empty() || s.frequency <= 0) continue;
        if (r < s.frequency) return index(k, i);
        r -= s.frequency;
    }
    return -1;
}

// File: "T7PUNSH1", then per slot: int32 frequency, int32 count, count bytes.
bool Bank::save(const std::wstring& path) const {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    bool ok = fwrite("T7PUNSH1", 1, 8, f) == 8;
    for (const Slot& s : slots) {
        int32_t hdr[2] = { s.frequency, static_cast<int32_t>(s.frames.size()) };
        ok = ok && fwrite(hdr, sizeof hdr, 1, f) == 1;
        if (!s.frames.empty()) ok = ok && fwrite(s.frames.data(), 1, s.frames.size(), f) == s.frames.size();
    }
    fclose(f);
    return ok;
}

bool Bank::load(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char magic[8] = {};
    Bank tmp;
    bool ok = fread(magic, 1, 8, f) == 8 && memcmp(magic, "T7PUNSH1", 8) == 0;
    for (Slot& s : tmp.slots) {
        if (!ok) break;
        int32_t hdr[2] = {};
        ok = fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] >= 0 && hdr[0] <= kMaxFrequency && hdr[1] >= 0 && hdr[1] <= kMaxFrames;
        if (!ok) break;
        s.frequency = hdr[0];
        s.frames.resize(hdr[1]);
        if (hdr[1]) ok = fread(s.frames.data(), 1, hdr[1], f) == static_cast<size_t>(hdr[1]);
    }
    fclose(f);
    if (ok) *this = tmp;          // all-or-nothing: a damaged file never wipes the loaded bank
    return ok;
}

void Recorder::start(int slot, bool waitTrigger, int countdownFrames) {
    if (slot < 0 || slot >= kSlots) return;
    slot_ = slot; waitTrigger_ = waitTrigger; waited_ = 0;
    countdownLen_ = countdownFrames > 0 ? countdownFrames : 1;
    countdown_ = countdownLen_; take_.clear(); pre_.clear(); lastInput_ = -1; state_ = RecState::Countdown;
}

void Recorder::trigger() {
    if (state_ == RecState::WaitTrigger) state_ = RecState::Recording;
}

void Recorder::tick(Frame input, bool startPressed) {
    switch (state_) {
    case RecState::Countdown:
        pre_.push_back(input);
        if (static_cast<int>(pre_.size()) > kPreRollFrames) pre_.erase(pre_.begin());
        if (--countdown_ <= 0) {
            state_ = waitTrigger_ ? RecState::WaitTrigger : RecState::Recording; waited_ = 0;
            // the take starts with inputs pressed in the last frames of the countdown (not ones held from before)
            // Start at the first change inside the window: a held direction (down for WS) doesn't void the buffer,
            // and nothing held unchanged through the whole window is recorded.
            size_t first = 1;
            while (first < pre_.size() && pre_[first] == pre_.front()) ++first;
            if (!waitTrigger_ && !pre_.empty() && (pre_.front() == 0 || first < pre_.size())) {
                if (pre_.front() != 0) pre_.erase(pre_.begin(), pre_.begin() + first);
                TrimLeadingNeutral(pre_);
                take_ = pre_;
                for (int i = 0; i < static_cast<int>(take_.size()); ++i) if (take_[i]) lastInput_ = i;
            }
            pre_.clear();
        }
        break;
    case RecState::WaitTrigger:
        ++waited_;
        if (startPressed) state_ = RecState::Confirm;          // gave up before the low was blocked: empty take
        break;
    case RecState::Recording: {
        bool done = startPressed;
        if (!done) {
            take_.push_back(input);
            if (input != 0) lastInput_ = static_cast<int>(take_.size()) - 1;
            int n = static_cast<int>(take_.size());
            done = (lastInput_ >= 0 && n - 1 - lastInput_ >= kQuietFrames) || n >= kMaxFrames;
        }
        if (done) {
            take_.resize(static_cast<size_t>(lastInput_ + 1));      // drop the quiet tail (nothing pressed = empty take)
            TrimLeadingNeutral(take_); TrimToFirstAttack(take_); state_ = RecState::Confirm;
        }
        break;
    }
    default: break;
    }
}

void Recorder::confirm(ConfirmChoice c, Bank& bank) {
    if (state_ != RecState::Confirm) return;
    switch (c) {
    case ConfirmChoice::Keep: {
        Slot& s = bank.slots[slot_];
        if (!take_.empty()) {
            if (s.empty() && s.frequency == 0) s.frequency = kDefaultFrequency;
            s.frames = take_;
        }
        state_ = RecState::Idle; break;
    }
    case ConfirmChoice::Again:
        take_.clear(); pre_.clear(); lastInput_ = -1; countdown_ = countdownLen_; waited_ = 0; state_ = RecState::Countdown; break;
    case ConfirmChoice::Cancel:
        take_.clear(); state_ = RecState::Idle; break;
    }
}

// Frame 1 of a punish = your first button press. Direction-only frames before it are dropped (down held for WS,
// releases from mashing), unless they form a motion (2+ different directions in the 8 frames before the press).
void TrimToFirstAttack(std::vector<Frame>& f) {
    const Frame kButtons = IN_1 | IN_2 | IN_3 | IN_4;
    size_t b = 0;
    while (b < f.size() && !(f[b] & kButtons)) ++b;
    if (b == 0 || b == f.size()) return;
    size_t from = b > 8 ? b - 8 : 0, keep = b;
    Frame firstDir = 0; bool motion = false;
    for (size_t i = from; i < b; ++i) {
        Frame d = f[i] & ~kButtons;
        if (!d) continue;
        if (!firstDir) { firstDir = d; keep = i; } else if (d != firstDir) motion = true;
    }
    f.erase(f.begin(), f.begin() + (motion ? keep : b));
}

void TrimLeadingNeutral(std::vector<Frame>& f) {
    size_t i = 0;
    while (i < f.size() && f[i] == 0) ++i;
    f.erase(f.begin(), f.begin() + i);
}

} // namespace t7plus::punish
