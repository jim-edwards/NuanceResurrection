#ifndef FrameLoopH
#define FrameLoopH

#include "basetypes.h"
#include <cstdint>

class StateWriter;
class StateReader;

// The emulation loop of nuance-cli, which the Linux standalone also runs to record and play input
// (--record, --play): emulated time is cut into frames of 1/60 s, and the frontend changes the controller
// state only between two frames. With deterministic timing (timer.h) a script of input stamped with frame
// numbers then plays the same way every time, whichever frontend runs it.
//
// The timers fire, and audio periods are pushed, on emulated time. The pushed audio either goes to
// audioOut right away, or, without audioOut, stays in the host audio ring for the audio device; when the
// device falls behind and the ring is full, that period's samples are lost but the game sees it played,
// so the emulation never waits for the device.
class FrameLoop
{
public:
  static constexpr uint64 FRAME_US = 16667; // 1/60 s

  enum Result
  {
    FRAME,      // frame counts a new frame
    HALTED,     // every MPE stopped
    BREAKPOINT  // an MPE reached its breakpoint (bRun is false)
  };

  // Once the game is loaded and MPE3 started: frame 0 begins now
  void Start();

  // Runs the emulation until the next frame begins, then returns FRAME. A HALTED or BREAKPOINT seen
  // in the loop iteration that began the frame comes from the next call
  Result RunFrame();

  uint64 frame = 0;  // frames since Start()
  uint64 fields = 0; // video fields since Start()

  // Each pushed audio period, as 16-bit stereo frames, with the emulated time it was pushed at
  void (*audioOut)(void *ctx, const int16_t *samples, uint32 count, uint64 now, uint32 rate) = nullptr;
  void *audioCtx = nullptr;

  // The frontend's run flag: false once an MPE reached its breakpoint (StopEmulation()), then RunFrame()
  // returns BREAKPOINT
  const bool *run = nullptr;

  // false: go on while every MPE is stopped (they can wait for an interrupt), as a frontend people play does
  bool stopWhenHalted = true;

  // Save states (SaveState.cpp): where the loop is in emulated time
  void SaveState(StateWriter &w) const;
  bool LoadState(StateReader &r);

  // Called after each loop iteration's ExecuteCycle(), for nuance-cli's --watch and --profile-from
  void (*afterCycle)(void *ctx) = nullptr;
  void *afterCycleCtx = nullptr;

private:
  uint64 nextFrameUs = 0, now = 0;
  uint64 lastTime0 = 0, lastTime1 = 0, lastTime2 = 0, lastTime3 = 0, lastTime4 = 0;
  static constexpr uint64 PE_AUDIO_RESYNC_US = 100000;
  uint64 peAudioUs = 0; // emulated time the presentation engine's next sample plays at
  Result pending = FRAME; // HALTED or BREAKPOINT for the next call
  int16_t audioScratch[65536];
};

#endif
