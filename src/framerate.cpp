// ghsmashhits - frame rates above 60: the emulated vertical blank at the chosen rate.
//
// No patch for a higher frame rate exists for any Guitar Hero (Xenia Canary's game patches, RPCS3's patches,
// 2026-10-25): they run at 60 on the consoles. The game's own pacing (sub_8241D640, the render thread presenting a
// frame) is all vertical blanks:
// - one frame in flight: it waits until the swap counter 0x82A92330 (sub_822D1D88; the swap callback sub_822D1BE0
//   adds one when a frame is shown) passes the previous frame's;
// - then the present interval, from the global 0x828482B0 (1 in the image, written by no code): 1 = every vertical
//   blank (the vblank callback sub_822D1B98 counts them at 0x82A92320), 2 = every second one, 0 = immediate.
// The engine's clock is real time: the main thread measures each frame with the time base (sub_822E5498) and the
// game scales by the frame's duration in seconds. So with the SDK's emulated vblank at a higher rate
// (video_mode_refresh_rate, which src/options.cpp sets from ghsmashhits_frame_rate) the game presents at that rate
// and keeps its speed: at 120 Hz it ran at 120 FPS (8.33 ms per frame in a song), and the career's first song took as
// long from its start to the bot's failure as at 60 (74.5 s and 75.8 s, a screenshot per second). With vsync off
// (the vblank every millisecond) it ran at about 660 FPS in the menus: the game has no cap of its own.
//
// The waits of src/thread_waits.cpp follow the vblank's rate (VblankPeriod).

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

REXCVAR_DEFINE_INT32(ghsmashhits_frame_rate, 60, "GHSmashHits",
                     "Frame rate: 60 as on the console, or 72, 75, 90, 100, 120, 144, 160, 165 or 240, or with V-Sync "
                     "off 300, 360, 480 or 1000 (experimental; the launcher's Unlimited): the emulated vertical blank runs "
                     "at that rate (video_mode_refresh_rate, set at startup) and the game presents on every one; its "
                     "clock is real time, so it keeps its speed");

REXCVAR_DEFINE_BOOL(ghsmashhits_frame_rate_fix, true, "GHSmashHits",
                    "With the vertical blank above 60 Hz: what the game counts in frames keeps the console's speed "
                    "(script waits in game frames, the whammy on sustains, the loading screen's animations, clocks "
                    "counted in vertical blanks) "
                    "and scripts are given the button presses of the frames they skip (false = those run faster, to "
                    "compare)");

// The engine keeps its vertical blanks per second in the global 0x82838E88: 60, or 50 for a PAL video mode
// (sub_822DA540, sub_82382C20; a script can set it, sub_823ECDB0). Some of its clocks count vertical blanks and
// divide by it, so they would run as many times faster as the vblank's rate is above 60 (no visible case known: the
// star and the calibration Gustavo saw run fast were the loading screen and script waits, below). Those divisions use
// the global times the vblank's rate over 60. The global itself is left alone: other code compares it with 60
// (sub_82169CC0 takes a 50 Hz branch otherwise) or uses it as the console's 60ths for per-frame steps measured in real
// time.
namespace {

// The emulated vertical blanks per second (the SDK's vblank thread): video_mode_refresh_rate with vsync, one a
// millisecond without. Read once a second.
double VblankRate() {
  thread_local double rate = 60.0;
  thread_local std::chrono::steady_clock::time_point read;
  const auto now = std::chrono::steady_clock::now();
  if (read == std::chrono::steady_clock::time_point{} || now - read > std::chrono::seconds(1)) {
    read = now;
    rate = rex::cvar::Query<bool>("vsync")
               ? std::clamp(rex::cvar::Query<double>("video_mode_refresh_rate"), 24.0, 1000.0)
               : 1000.0;
  }
  return rate;
}

// The script waits counted in game frames ("Wait N gameframe(s)", 313 in the game's scripts; the script function
// sub_823939B8 sets type 1 through sub_8242AE68, or type 8 through sub_8242AE18): when each began and its count.
struct FrameWait {
  std::chrono::steady_clock::time_point start;  // when it would begin at 60 frames a second
  std::chrono::steady_clock::time_point end;    // start + frames / 60 s
};
std::mutex g_frame_waits_mutex;
std::unordered_map<uint32_t, FrameWait> g_frame_waits;  // by the wait's guest address (the script + 168)

bool HighRate() { return REXCVAR_GET(ghsmashhits_frame_rate_fix) && VblankRate() != 60.0; }

// The game's vertical blanks per second scaled to the emulated rate (unchanged at 60 Hz).
void ScaleVblankRate(PPCRegister& rate) {
  if (!REXCVAR_GET(ghsmashhits_frame_rate_fix)) {
    return;
  }
  const double vblank_rate = VblankRate();
  if (vblank_rate != 60.0) {
    rate.u64 = uint64_t(int64_t(std::lround(double(int32_t(rate.u32)) * vblank_rate / 60.0)));
  }
}

}  // namespace

// [[midasm_hook]] 0x824B2C40 and 0x824B2EC8 (sub_824B2AD8): before "extsw r8,r30" / "extsw r11,r30", r30 = the
// game's vertical blanks per second, which divides a clock counted in vertical blanks (the vblank counter
// sub_822D1D98 less the clock's start and its time paused, kept by sub_824B1218) into seconds, and turns seconds back
// into vertical blanks. The clock is advanced by sub_824B5BA0 for an object's virtual update (sub_823B9F58).
void GHSmashHitsVblankClockHook(PPCRegister& r30) { ScaleVblankRate(r30); }

// [[midasm_hook]] 0x822D1D18 (sub_822D1CF8): before "extsw r5,r10", r10 = the game's vertical blanks per second,
// which divides the frame's duration in vertical blanks (the swap callback's history) into its time at +48 of the
// timing block 0x82A921E8.
void GHSmashHitsVblankFrameTimeHook(PPCRegister& r10) { ScaleVblankRate(r10); }

// Script waits in game frames: sub_8242B168, each frame, takes one from the count at +4 of a type 1 or 8 wait and ends
// the wait in the frame after it reaches 0; its first update comes in the frame the script set the wait, so "Wait N
// gameframes" lasts N frames: N / 60 s on the console, half that at 120 FPS (Gustavo: the calibration's beeps and
// targets ran fast; the calibration's beeps are 64 waits of 1 game frame each, 1.066 s).
// Above 60 Hz the count is held above 0 and let reach 0 in the frame before the one nearest the wait's end at 60
// frames a second, so the wait ends within half a frame of it. A wait set right as the previous one on the same script
// ended (a loop) begins at that one's end at 60 frames a second, not at the frame it was set in, so a loop keeps the
// console's pace on average whatever the frame rate (at 160 Hz a 1-frame wait can only last 12.5 or 18.75 ms).
// Measured with a temporary probe of PlaySound: the calibration's beeps every 1.066 s at 60; 0.533 s at 120 without
// this; 1.33 to 1.46 s with its first version, which ended each wait in the first frame after its end (late by up to a
// frame, and by a whole one whenever a frame came a little early).
namespace {

double FrameSeconds() { return 1.0 / VblankRate(); }

// The scripts whose game-frame waits are not held (below), and the name of the script a wait belongs to (+48 of the
// wait).
constexpr uint32_t kStarPowerDrainScript = 0x74B936AB;
// "begin BandManager_PrepareBandForRender Wait 1 gameframe repeat" (the same script as GH Metallica's): the script
// function (sub_8211E340 -> sub_8211D6D8) has each musician place his instrument's strings (sub_82121DD8: each string's
// start, end, the point the fretting finger presses and the point that vibrates, in the world, from the instrument's
// bones this frame). Held to 60 passes a second, the strings were placed every second or third frame at 120 or 160 FPS
// and stayed where the guitar had been in between: they shook around a guitar that moved (Gustavo in GH Metallica,
// 2026-11-04: his character's, while playing; a temporary probe there recorded them every 16.7 ms at 120 FPS).
constexpr uint32_t kBandRenderScript = 0x827BA6B0;
// button_checker: ButtonCheckerPerFrame (sub_8219B398), the player's input object (sub_82105AE0 or
// sub_82106870) and sub_82147788, which takes 20 pixels * the frame's time / 0.1 s off each fret's height after a
// hit. Held to 60 passes a second the frets fell back in 266 ms at 160 FPS (measured in GH5), 100 ms every frame, as
// at 60.
constexpr uint32_t kButtonCheckerScript = 0x716BADDC;
// begin_song_after_intro (start_gem_scroller's): waits a game frame per pass until the song's clock reaches the music's
// start, then unpauses the music (SongUnPause). Held to 60 passes a second the music started up to 16.7 ms after its
// time above 60 FPS; every frame, within a frame of it (GH Warriors of Rock's src/framerate.cpp and GH Metallica's;
// local_docs/04).
constexpr uint32_t kSongAfterIntroScript = 0x647F97EE;

uint32_t WaitingScript(uint32_t wait) {
  auto* kernel = rex::system::kernel_state();
  const uint8_t* base = kernel && kernel->memory() ? kernel->memory()->virtual_membase() : nullptr;
  if (!base) {
    return 0;
  }
  uint32_t name;
  std::memcpy(&name, base + wait + 48, 4);
  return __builtin_bswap32(name);
}

}  // namespace

// [[midasm_hook]] at the entry of sub_8242AE68 and sub_8242AE18 (setting a game-frame wait): r3 = the wait, r4 = N.
void GHSmashHitsFrameWaitSetHook(PPCRegister& r3, PPCRegister& r4) {
  if (!HighRate()) {
    return;
  }
  // A script that measures its own time runs every frame, as the game wrote it. The star power's drain (script
  // 0x74B936AB) waits one game frame per pass and takes current_deltatime (the frame's time) off the meter each pass,
  // or GetFrameLength's in a band: held to 60 passes a second it drained 60 frames' time a second, and at 160 FPS star
  // power lasted 160 / 60 times as long (Gustavo, in GH Metallica and GH Van Halen). It is the only script of the game's 7868
  // that waits in game frames and takes off either.
  // The band's strings, the frets' fall and the music's start run every frame too (kBandRenderScript,
  // kButtonCheckerScript, kSongAfterIntroScript). The waiting script's name is at +48 of its wait (+216 of the script,
  // as in GH Metallica).
  const uint32_t script = WaitingScript(r3.u32);
  if (script == kStarPowerDrainScript || script == kBandRenderScript || script == kButtonCheckerScript ||
      script == kSongAfterIntroScript) {
    std::lock_guard lock(g_frame_waits_mutex);
    g_frame_waits.erase(r3.u32);
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto frame = std::chrono::duration<double>(FrameSeconds());
  std::lock_guard lock(g_frame_waits_mutex);
  FrameWait& wait = g_frame_waits[r3.u32];
  const bool follows = wait.end != std::chrono::steady_clock::time_point{} &&
                       std::chrono::abs(std::chrono::duration<double>(now - wait.end)) <= 1.5 * frame;
  wait.start = follows ? wait.end : now;
  wait.end = wait.start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              std::chrono::duration<double>(double(int32_t(r4.u32)) / 60.0));
}

// [[midasm_hook]] 0x8242B1AC (sub_8242B168, a game-frame wait's count above 0): before "addi r11,r11,-1" and its
// store to +4, r3 = the wait, r11 = the count. Set to 1 (it becomes 0, the wait ends next frame) once the wait's end is
// less than a frame and a half away, so that next frame is the one nearest to it; else to 2 (it stays waiting).
void GHSmashHitsFrameWaitCountHook(PPCRegister& r3, PPCRegister& r11) {
  if (!HighRate()) {
    return;
  }
  std::chrono::steady_clock::time_point end;
  {
    std::lock_guard lock(g_frame_waits_mutex);
    auto it = g_frame_waits.find(r3.u32);
    if (it == g_frame_waits.end()) {
      return;
    }
    end = it->second.end;
  }
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true)) {
    REXLOG_INFO("[frame rate] script waits in game frames last as at 60 FPS (vblank at {:.0f} Hz)", VblankRate());
  }
  const double left = std::chrono::duration<double>(end - std::chrono::steady_clock::now()).count();
  r11.u64 = left < 1.5 * FrameSeconds() ? 1 : 2;
}

// Button presses polled by scripts: the script function ControllerMake (sub_823B7D50; GuitarControllerMake calls it)
// tests the bits of the buttons pressed since the previous update (+52 of a controller's input state; sub_8239C5E8
// updates the four controllers' once a frame, +48 = held, +52 = pressed, +56 = released), so a press shows for one
// frame. A script whose game-frame waits are held (above) runs only every second frame or so at 120 Hz and missed the
// presses of the frames between (Gustavo: the video calibration's strums counted only sometimes; a probe at 160: the
// calibration's script polled every 2 or 3 frames and 3 of 7 strums fell in frames between, 7 of 7 seen with this; the
// audio calibration polls the same way). Each script is given the presses of the updates since its previous run that
// it did not see, once, from the last 60th of a second and a frame: they are added to the state's pressed bits while
// its ControllerMake runs, then the bits are put back. check_for_star_power (guitar_input.qb, a pass a game frame)
// reads Select (Star Power) the same way, through its script function check_for_star_power_CFunc (sub_8219CBD0; its
// sub_823B7908 reads bit 0x100 of the same +52): at 120 FPS about half of the Select presses fell in frames it skipped
// and Star Power needed several (GH Warriors of Rock's finding, its 1eb927b; the same code here as in GH Metallica,
// local_docs/04), so it
// is given them too, with a record of its own.
namespace {

// Enough for the updates between two runs of a script held to 60 a second at up to 1000 frames a second (16); with
// 8, presses were lost above about 480 (GH Warriors of Rock's measurement).
constexpr int kKeptUpdates = 32;

struct InputUpdates {
  uint32_t state = 0;  // the input state's guest address
  uint32_t seq = 0;    // updates so far
  uint32_t pressed[kKeptUpdates] = {};
  std::chrono::steady_clock::time_point when[kKeptUpdates] = {};
};

struct ScriptPolls {
  uint32_t run_seq = 0;   // the state's update at the script's current run
  uint32_t prev_seq = 0;  // and at its previous run
  std::chrono::steady_clock::time_point last;
};

struct PatchedState {
  uint32_t state, written, original;
};

std::mutex g_input_mutex;
InputUpdates g_input[4];
std::unordered_map<uint64_t, ScriptPolls> g_script_polls;  // by script << 32 | state
thread_local PatchedState g_patched[4];
thread_local int g_patched_count = 0;
thread_local PatchedState g_star_patched[4];
thread_local int g_star_patched_count = 0;

uint8_t* GuestBase() {
  auto* kernel = rex::system::kernel_state();
  return kernel && kernel->memory() ? kernel->memory()->virtual_membase() : nullptr;
}

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, 4);
  return __builtin_bswap32(value);
}

void StoreWord(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(base + address, &value, 4);
}

}  // namespace

// [[midasm_hook]] 0x8239C7AC (sub_8239C5E8, after the input state's held, pressed and released bits are stored):
// r30 = the state, r9 = the pressed bits.
void GHSmashHitsInputUpdateHook(PPCRegister& r30, PPCRegister& r9) {
  if (!HighRate()) {
    return;
  }
  std::lock_guard lock(g_input_mutex);
  for (InputUpdates& input : g_input) {
    if (input.state == r30.u32 || input.state == 0) {
      input.state = r30.u32;
      const int slot = int(++input.seq % kKeptUpdates);
      input.pressed[slot] = r9.u32;
      input.when[slot] = std::chrono::steady_clock::now();
      return;
    }
  }
}

namespace {

// A script polling the pressed bits (r4 at its script function's entry) is given the presses of the updates since its
// previous run that it did not see: they are added to the states' bits at +52 and recorded in patched. Returns the bits
// given.
uint32_t GiveSkippedPresses(uint32_t script, PatchedState* patched, int& count) {
  count = 0;
  uint8_t* base = GuestBase();
  if (!HighRate() || !base) {
    return 0;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto window = std::chrono::duration<double>(1.0 / 60.0 + FrameSeconds());
  std::lock_guard lock(g_input_mutex);
  if (g_script_polls.size() > 256) {
    std::erase_if(g_script_polls, [&](const auto& entry) { return now - entry.second.last > std::chrono::seconds(1); });
  }
  uint32_t given = 0;
  for (const InputUpdates& input : g_input) {
    if (input.state == 0) {
      continue;
    }
    ScriptPolls& polls = g_script_polls[uint64_t(script) << 32 | input.state];
    if (polls.last == std::chrono::steady_clock::time_point{} || now - polls.last > window * 4) {
      polls.run_seq = polls.prev_seq = input.seq;  // a script new to polling: only the current update
    } else if (polls.run_seq != input.seq) {
      polls.prev_seq = polls.run_seq;
      polls.run_seq = input.seq;
    }
    polls.last = now;
    uint32_t missed = 0;
    const uint32_t kept = polls.run_seq >= kKeptUpdates ? polls.run_seq - kKeptUpdates + 1 : 1;
    for (uint32_t seq = std::max(polls.prev_seq + 1, kept); seq < polls.run_seq; ++seq) {
      const int slot = int(seq % kKeptUpdates);
      if (now - input.when[slot] <= window) {
        missed |= input.pressed[slot];
      }
    }
    const uint32_t original = LoadWord(base, input.state + 52);
    if (missed & ~original) {
      StoreWord(base, input.state + 52, original | missed);
      patched[count++] = {input.state, original | missed, original};
      given |= missed & ~original;
    }
  }
  return given;
}

// At the script function's exit: the pressed bits recorded in patched put back.
void TakeBackPresses(const PatchedState* patched, int& count) {
  uint8_t* base = GuestBase();
  for (int i = 0; i < count && base; ++i) {
    if (LoadWord(base, patched[i].state + 52) == patched[i].written) {
      StoreWord(base, patched[i].state + 52, patched[i].original);
    }
  }
  count = 0;
}

}  // namespace

// [[midasm_hook]] at the entry of sub_823B7D50 (ControllerMake): r4 = the script.
void GHSmashHitsButtonPollHook(PPCRegister& r4) { GiveSkippedPresses(r4.u32, g_patched, g_patched_count); }

// [[midasm_hook]] 0x823B7E10 (sub_823B7D50's exit, every path): the pressed bits put back.
void GHSmashHitsButtonPollEndHook() { TakeBackPresses(g_patched, g_patched_count); }

// [[midasm_hook]] at the entry of sub_8219CBD0 (check_for_star_power_CFunc): r4 = the script. Its own record, so a
// ControllerMake between its entry and its exit would not lose it.
void GHSmashHitsStarPowerPollHook(PPCRegister& r4) {
  const uint32_t given = GiveSkippedPresses(r4.u32, g_star_patched, g_star_patched_count);
  static std::atomic<int> logged{0};
  if ((given & 0x100) && logged.fetch_add(1) < 20) {
    REXLOG_INFO("[frame rate] star power: a Back press from a frame check_for_star_power skipped was given to it");
  }
}

// [[midasm_hook]] 0x8219D628, 0x8219D6D0 and 0x8219D830 (sub_8219CBD0's three exits, addi r1,r1,1600): the pressed bits
// put back.
void GHSmashHitsStarPowerPollEndHook() { TakeBackPresses(g_star_patched, g_star_patched_count); }

// The whammy on a sustain (the note hold update sub_82148A18 -> sub_82146200, run every frame for each player:
// sub_82137B50 -> sub_8214A870 -> sub_8214A3B8, 120 calls a second at 120 FPS): sub_821431A0 (the whammy bar;
// sub_82146020 for the touch strip) compares the bar's position (0 at rest to 1) with the previous frame's and, if it
// moved more than 0.03, sets a countdown at +49628 to 5; sub_82146200 takes one from it each frame and, while above 0,
// the player is whammying (star power grows by the frame's time); after 5 frames in a row of whammying or not
// (+49632, +49636) it tells the held frets (sub_82130028), and a star power sustain turns blue or back. Above 60 Hz a
// frame's movement is smaller and 5 frames are shorter (Gustavo at 120: the blue came and went while he moved the
// bar). The position is compared with the one from a 60th of a second before, and the 5 frames are 5 / 60 s.
namespace {

// A 60th of a second back at up to 1000 frames a second: 17 samples (8 reached it up to about 480).
constexpr int kWhammySamples = 32;

struct WhammySamples {
  std::chrono::steady_clock::time_point when[kWhammySamples] = {};
  float position[kWhammySamples] = {};
  int next = 0;
};

std::mutex g_whammy_mutex;
std::unordered_map<uint64_t, WhammySamples> g_whammy;  // by the note hold object << 1 | axis

// The position the previous frame's is replaced by: the sample nearest a 60th of a second before (the newest at
// least that less half a frame old, if not more than a frame and a half over it); else the game's own.
void CompareWhammyOverSixtieth(int axis, uint32_t object, PPCRegister& position, PPCRegister& previous) {
  if (!HighRate()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const double frame = FrameSeconds();
  std::lock_guard lock(g_whammy_mutex);
  WhammySamples& samples = g_whammy[uint64_t(object) << 1 | uint64_t(axis)];
  for (int i = 1; i <= kWhammySamples; ++i) {
    const int slot = (samples.next - i) & (kWhammySamples - 1);
    const double age = std::chrono::duration<double>(now - samples.when[slot]).count();
    if (age >= 1.0 / 60.0 - 0.5 * frame) {
      if (age <= 1.0 / 60.0 + 1.5 * frame) {
        previous.f64 = samples.position[slot];
      }
      break;
    }
  }
  samples.when[samples.next] = now;
  samples.position[samples.next] = float(position.f64);
  samples.next = (samples.next + 1) & (kWhammySamples - 1);
}

int WhammyFrames(int frames) { return int(std::lround(frames * VblankRate() / 60.0)); }

}  // namespace

// [[midasm_hook]] 0x82143310 and 0x8214340C (sub_821431A0) and 0x8214619C (sub_82146020): before "fsubs" of the
// position and the previous frame's: r30 / r31 = the note hold object, f30 / f0 = the position, f13 / f0 = the previous.
void GHSmashHitsWhammyHook(PPCRegister& object, PPCRegister& position, PPCRegister& previous) {
  CompareWhammyOverSixtieth(0, object.u32, position, previous);
}

// [[midasm_hook]] 0x82143420 (sub_821431A0, a controller's second axis): r30, f29 = the position, f0 = the previous.
void GHSmashHitsWhammy2Hook(PPCRegister& object, PPCRegister& position, PPCRegister& previous) {
  CompareWhammyOverSixtieth(1, object.u32, position, previous);
}

// [[midasm_hook]] 0x82143340, 0x82143440 (r10) and 0x821461C8 (r9): the countdown of 5 frames before it is stored.
void GHSmashHitsWhammyCountdownHook(PPCRegister& frames) {
  if (HighRate()) {
    frames.u64 = uint64_t(WhammyFrames(int32_t(frames.u32)));
  }
}

// [[midasm_hook]] 0x82146400 and 0x821464DC (sub_82146200): before "cmpwi cr6,r11,5", r11 = the frames in a row of
// whammying or not (dead after the comparison): 5 when they reach 5 / 60 s.
void GHSmashHitsWhammyStateHook(PPCRegister& r11) {
  if (HighRate()) {
    r11.u64 = int32_t(r11.u32) == WhammyFrames(5) ? 5 : 0;
  }
}

// The loading screen (sub_824C3EE0, drawn every frame while a byte is set: sub_823A5600 ->
// sub_823F8FC8) animates by the frame, not by time:
// - the boot's spinning star (sub_824C3B68: the four vertices of the mesh at [0x82C78EE4 + 80] turned about
//   their center by 0.06 radians each frame, 3.6 a second at 60);
// - the icon the script function DisplayLoadingScreen can give it (sub_823F94C0, its state at 0x828478F0, set through
//   sub_823F9048) turns by a whole number of degrees each frame (+48, added to the angle at +44; not seen);
// - in its mode 2 (not seen) a grid waves with two phases that advance by constants each frame.
// Above 60 Hz the steps are scaled by 60 / the rate; the icon's fraction of a degree is carried to the next frame.
// (Its flipbook, sub_824C3DB8, already runs on the time base.)
namespace {

double FrameStepScale() { return 60.0 / VblankRate(); }

}  // namespace

// [[midasm_hook]] 0x824C3C7C (sub_824C3B68): after "lfd f31,4208(r10)", f31 = the star's turn in radians each frame.
void GHSmashHitsLoadingStarHook(PPCRegister& f31) {
  if (HighRate()) {
    f31.f64 *= FrameStepScale();
  }
}

// [[midasm_hook]] 0x823F950C (sub_823F94C0): before "add r11,r10,r11", r10 = the icon's step in degrees, r11 = its angle.
void GHSmashHitsLoadingSpinnerHook(PPCRegister& r10) {
  if (!HighRate()) {
    return;
  }
  static double carry = 0.0;  // only the render thread draws the loading screen
  const double step = double(int32_t(r10.u32)) * FrameStepScale() + carry;
  const double whole = std::floor(step);
  carry = step - whole;
  r10.u64 = uint64_t(int64_t(whole));
}

// [[midasm_hook]] 0x824C4108 and 0x824C4118 (sub_824C3EE0's mode 2): before "fadds f0,f0,f29" and "fadds f0,f13,f0",
// f29 / f0 = the step each wave phase advances by.
void GHSmashHitsLoadingWaveHook(PPCRegister& step) {
  if (HighRate()) {
    step.f64 = double(float(step.f64 * FrameStepScale()));
  }
}

// The physics (Havok): sub_823B8788, once a frame, steps the world (sub_8263A2E8, then sub_8263A2F0) by the game's
// time scale (sub_822D1DB8, 1 while the game runs) times a fixed 1/60 s (0x82022CE4), not by the frame's time, as GH
// Aerosmith's engine does (its src/framerate.cpp; there the bodies that follow the animated bones, by velocity =
// (target - position) / the frame's time, overshot 2.67 times at 160 and the hair and cables stretched in spikes). The
// world ran 2.67 times as fast at 160 (GH Metallica's, found while looking for its guitars' strings, which were not
// this: kBandRenderScript above). Above 60 Hz the world is stepped by the frame's own time when it is shorter than
// 1/60 s: the measured frame time sub_822D2060 keeps at +52 of the timer block 0x82A921E8 (clamped as the game clamps
// it), so the physics keeps real time.
// [[midasm_hook]] 0x823B87D4 (sub_823B8788: after "lfs f31,11492(r11)", the step's 1/60 s, before "fmuls f1,f1,f31" and
// the world's two calls): f31 = the step.
void GHSmashHitsPhysicsStepHook(PPCRegister& f31) {
  constexpr uint32_t kFrameTime = 0x82A921E8 + 52;  // float, seconds
  uint8_t* base = GuestBase();
  if (!base || !HighRate()) {
    return;
  }
  const uint32_t bits = LoadWord(base, kFrameTime);
  float frame;
  std::memcpy(&frame, &bits, 4);
  if (frame > 0.0f && frame < f31.f64) {
    f31.f64 = frame;
  }
}

// The strings' vibration. Each musician's strings (the band manager's entries, 328 bytes from [0x82945530] + 24): a
// note's strum plucks them (sub_8211EFC8: amplitude 0.002 at +264 + 4 i, timer at +288 + 4 i set to 0); each frame
// sub_8211CC70 multiplies each amplitude by 0.99 (the script global 0xB70CCCA3) and adds the frame's time to its timer;
// sub_82121DD8 places each string displaced by amplitude * sin(2 pi * 62 Hz (0xFD146572) * timer). At 60 FPS a 62 Hz
// vibration sampled 60 times a second shows as a slow wobble of 62 - 60 = 2 Hz, what the console shows; placed every
// frame above 60 (kBandRenderScript), the real 62 Hz would show, and the 0.99 a frame fades it faster. Above 60 Hz the
// frequency is the one 60 FPS shows (the same at the 60 FPS frames' times, smooth between them) and the fade 0.99 per
// 60th of a second. (GH Metallica's shaking strings were the placing held to 60 passes a second, not this.)
// [[midasm_hook]] 0x82121E58 (sub_82121DD8: after the call returning the frequency, before "fmr f29,f1"): f1 = Hz.
void GHSmashHitsStringFrequencyHook(PPCRegister& f1) {
  if (HighRate()) {
    f1.f64 -= 60.0 * std::round(f1.f64 / 60.0);
  }
}

// [[midasm_hook]] 0x8211CCAC (sub_8211CC70: after the call returning the fade, before the strings' loop): f1 = the
// amplitude's factor each frame.
void GHSmashHitsStringFadeHook(PPCRegister& f1) {
  if (HighRate() && f1.f64 > 0.0) {
    f1.f64 = double(float(std::pow(f1.f64, 60.0 / VblankRate())));
  }
}
