// Test of the Practice Punish core. Runs without the game. Build target: punish_core_test
#include "punish_core.h"
#include <cstdio>
#include <cmath>
using namespace t7plus::punish;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    std::mt19937 rng(1234);
    Bank b;
    // blank bank -> nothing to play
    CHECK(b.pick(Kind::Normal, rng) == -1);

    // weights: slot0 freq 2, slot1 freq 1, slot2 freq 0 (never), slot3 blank
    b.at(Kind::Normal, 0) = { {IN_1}, 2 };
    b.at(Kind::Normal, 1) = { {IN_2}, 1 };
    b.at(Kind::Normal, 2) = { {IN_3}, 0 };
    int n[kSlots] = {};
    const int N = 300000;
    for (int i = 0; i < N; ++i) { int s = b.pick(Kind::Normal, rng); CHECK(s >= 0); if (s >= 0) ++n[s]; }
    CHECK(n[2] == 0 && n[3] == 0);
    double ratio = double(n[0]) / n[1];
    std::printf("freq 2 vs 1 -> ratio %.3f (expect 2)\n", ratio);
    CHECK(std::fabs(ratio - 2.0) < 0.05);
    // full 0..9 range: 9 vs 1 -> 9x as likely, 5 vs 3 -> 5:3; setter clamps
    {
        Bank w; w.at(Kind::Normal, 0) = { {IN_1}, 1 }; w.at(Kind::Normal, 1) = { {IN_2}, 1 }; w.at(Kind::Normal, 2) = { {IN_3}, 1 };
        w.setFrequency(0, 9); w.setFrequency(1, 1); w.setFrequency(2, 0);
        int c[kSlots] = {};
        for (int i = 0; i < N; ++i) ++c[w.pick(Kind::Normal, rng)];
        std::printf("freq 9 vs 1 -> ratio %.3f (expect 9)\n", double(c[0]) / c[1]);
        CHECK(std::fabs(double(c[0]) / c[1] - 9.0) < 0.4 && c[2] == 0);
        w.setFrequency(0, 5); w.setFrequency(1, 3); for (int& x : c) x = 0;
        for (int i = 0; i < N; ++i) ++c[w.pick(Kind::Normal, rng)];
        std::printf("freq 5 vs 3 -> ratio %.3f (expect 1.667)\n", double(c[0]) / c[1]);
        CHECK(std::fabs(double(c[0]) / c[1] - 5.0 / 3.0) < 0.05);
        w.setFrequency(0, 12); CHECK(w.slots[0].frequency == kMaxFrequency);
        w.setFrequency(0, -1); CHECK(w.slots[0].frequency == 0);
        // a 9 survives save/load
        w.setFrequency(0, 9); CHECK(w.save(L"punish_f9.bin")); Bank r9; CHECK(r9.load(L"punish_f9.bin") && r9.slots[0].frequency == 9); _wremove(L"punish_f9.bin");
    }
    // kinds are independent
    CHECK(b.pick(Kind::WhileStanding, rng) == -1);
    b.at(Kind::WhileStanding, 4) = { {IN_D | IN_4}, 1 };
    CHECK(b.pick(Kind::WhileStanding, rng) == Bank::index(Kind::WhileStanding, 4));

    // record flow: countdown 3 s, neutral frames trimmed, Start ends the take
    Recorder r; Bank bank;
    r.start(0);
    CHECK(r.state() == RecState::Countdown && r.countdownSeconds() == 3);
    for (int i = 0; i < kCountdownFrames; ++i) r.tick(IN_1, false);       // input during countdown is ignored
    CHECK(r.state() == RecState::Recording);
    for (int i = 0; i < 20; ++i) r.tick(0, false);                         // idle before the first input
    r.tick(IN_1, false); r.tick(0, false); r.tick(IN_2, false);
    r.tick(0, true);                                                       // Start
    CHECK(r.state() == RecState::Confirm && r.recordedFrames() == 3);
    r.confirm(ConfirmChoice::Keep, bank);
    CHECK(bank.slots[0].frames.size() == 3 && bank.slots[0].frames[0] == IN_1 && bank.slots[0].frequency == kDefaultFrequency);

    // re-record same slot then CANCEL -> previous take survives
    r.start(0);
    for (int i = 0; i < kCountdownFrames; ++i) r.tick(0, false);
    r.tick(IN_4, false); r.tick(0, true);
    r.confirm(ConfirmChoice::Cancel, bank);
    CHECK(r.state() == RecState::Idle && bank.slots[0].frames.size() == 3 && bank.slots[0].frames[0] == IN_1);

    // AGAIN -> back to countdown, slot untouched
    r.start(0);
    for (int i = 0; i < kCountdownFrames; ++i) r.tick(0, false);
    r.tick(IN_3, false); r.tick(0, true);
    r.confirm(ConfirmChoice::Again, bank);
    CHECK(r.state() == RecState::Countdown && bank.slots[0].frames[0] == IN_1);

    // 30 s cap
    Recorder r2; r2.start(1);
    for (int i = 0; i < kCountdownFrames; ++i) r2.tick(0, false);
    for (int i = 0; i < kMaxFrames + 50; ++i) r2.tick(IN_F, false);
    CHECK(r2.state() == RecState::Confirm && r2.recordedFrames() == kMaxFrames);

    // frequency 0 set before recording is respected (stays "never" until changed)
    Bank b0; b0.slots[2].frequency = 0;
    Recorder r3; r3.start(2);
    for (int i = 0; i < kCountdownFrames; ++i) r3.tick(0, false);
    r3.tick(IN_1, false); r3.tick(0, true); r3.confirm(ConfirmChoice::Keep, b0);
    CHECK(b0.slots[2].frequency == kDefaultFrequency);   // blank slot + 0 -> 1 so a fresh recording actually plays
    b0.slots[2].frequency = 0;
    Recorder r4; r4.start(2);
    for (int i = 0; i < kCountdownFrames; ++i) r4.tick(0, false);
    r4.tick(IN_2, false); r4.tick(0, true); r4.confirm(ConfirmChoice::Keep, b0);
    CHECK(b0.slots[2].frequency == 0);   // existing slot keeps its 0

    // playback
    Player p; p.begin(bank.slots[0]);
    CHECK(p.next() == IN_1 && p.next() == 0 && p.next() == IN_2 && !p.active() && p.next() == 0);

    // save / load round trip, and a corrupt file leaves the bank alone
    std::wstring path = L"punish_test.bin";
    CHECK(bank.save(path));
    Bank l; CHECK(l.load(path));
    CHECK(l.slots[0].frames == bank.slots[0].frames && l.slots[0].frequency == bank.slots[0].frequency);
    { FILE* f; _wfopen_s(&f, path.c_str(), L"r+b"); fseek(f, 8, SEEK_SET); int32_t bad = 99; fwrite(&bad, 4, 1, f); fclose(f); }
    Bank keep = l; CHECK(!l.load(path)); CHECK(l.slots[0].frames == keep.slots[0].frames);
    _wremove(path.c_str());


    // auto-stop: waits for the first input, ends 2 s after the last one, quiet tail removed
    {
        Recorder ar; ar.start(0);
        for (int i = 0; i < kCountdownFrames; ++i) ar.tick(0, false);
        for (int i = 0; i < 500; ++i) ar.tick(0, false);                   // nothing pressed yet: keeps waiting
        CHECK(ar.state() == RecState::Recording);
        ar.tick(IN_4, false); for (int i = 0; i < 30; ++i) ar.tick(0, false); ar.tick(IN_4, false);   // pause inside the punish is kept
        for (int i = 0; i < kQuietFrames - 1; ++i) ar.tick(0, false);
        CHECK(ar.state() == RecState::Recording);
        ar.tick(0, false);
        CHECK(ar.state() == RecState::Confirm && ar.take().size() == 32 && ar.take().back() == IN_4);
        Recorder cap; cap.start(0); for (int i = 0; i < kCountdownFrames; ++i) cap.tick(0, false);
        for (int i = 0; i < kMaxFrames; ++i) cap.tick(IN_4, false);         // never quiet: 30 s cap
        CHECK(cap.state() == RecState::Confirm && cap.take().size() == static_cast<size_t>(kMaxFrames));
        // pre-roll: a press in the last frames of the countdown is the take's first frame
        Recorder pr; pr.start(0, false, 60);
        for (int i = 0; i < 57; ++i) pr.tick(0, false);
        pr.tick(IN_1, false); pr.tick(0, false); pr.tick(0, false);          // countdown ends here
        CHECK(pr.state() == RecState::Recording);
        for (int i = 0; i < kQuietFrames; ++i) pr.tick(0, false);
        CHECK(pr.state() == RecState::Confirm && pr.take().size() == 1 && pr.take()[0] == IN_1);
    }
    // WS recording: countdown -> wait for the blocked low -> record from the trigger frame
    {
        Bank wb; Recorder wr; int ws0 = Bank::index(Kind::WhileStanding, 0);
        wr.start(ws0, true);
        for (int i = 0; i < kCountdownFrames; ++i) wr.tick(IN_D, false);
        CHECK(wr.state() == RecState::WaitTrigger);
        for (int i = 0; i < 40; ++i) wr.tick(IN_D | IN_4, false);       // low being blocked: nothing recorded
        CHECK(wr.recordedFrames() == 0 && wr.waitedFrames() == 40);
        wr.trigger();
        CHECK(wr.state() == RecState::Recording);
        wr.tick(IN_4, false); wr.tick(0, false); wr.tick(0, true);
        CHECK(wr.state() == RecState::Confirm && wr.take().size() == 1 && wr.take()[0] == IN_4);   // quiet tail cut
        wr.confirm(ConfirmChoice::Keep, wb);
        CHECK(wb.at(Kind::WhileStanding, 0).frames.size() == 1 && wb.at(Kind::WhileStanding, 0).frequency == kDefaultFrequency);
        CHECK(wb.pick(Kind::Normal, rng) == -1 && wb.pick(Kind::WhileStanding, rng) == ws0);
        // trigger outside WaitTrigger does nothing; giving up while waiting = empty take, slot untouched
        Recorder g; g.trigger(); CHECK(g.state() == RecState::Idle);
        g.start(ws0, true); for (int i = 0; i < kCountdownFrames; ++i) g.tick(0, false);
        g.tick(0, true); CHECK(g.state() == RecState::Confirm && g.take().empty());
        g.confirm(ConfirmChoice::Keep, wb); CHECK(wb.at(Kind::WhileStanding, 0).frames.size() == 1);
        // Again from a WS take goes back through WaitTrigger
        g.start(ws0, true); for (int i = 0; i < kCountdownFrames; ++i) g.tick(0, false);
        g.trigger(); g.tick(IN_1, true); g.confirm(ConfirmChoice::Again, wb);
        for (int i = 0; i < kCountdownFrames; ++i) g.tick(0, false);
        CHECK(g.state() == RecState::WaitTrigger);
    }

    std::printf(g_fail ? "%d FAILED\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
