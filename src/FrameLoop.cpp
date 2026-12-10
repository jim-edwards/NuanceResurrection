#include "basetypes.h"
#include "FrameLoop.h"
#include "NuonEnvironment.h"
#include "mpe.h"
#include "timer.h"

extern NuonEnvironment nuonEnv;

void FrameLoop::Start()
{
  frame = fields = 0;
  now = useconds_since_start();
  nextFrameUs = now + FRAME_US;
  lastTime0 = lastTime1 = lastTime2 = lastTime3 = lastTime4 = now;
  peAudioUs = 0;
  pending = FRAME;
}

FrameLoop::Result FrameLoop::RunFrame()
{
  // Frames the last timer check already passed (host time can move on by several at once)
  if (now >= nextFrameUs)
  {
    frame++;
    nextFrameUs += FRAME_US;
    return FRAME;
  }
  if (pending != FRAME)
  {
    const Result r = pending;
    pending = FRAME;
    return r;
  }

  for (;;)
  {
    nuonEnv.ExecuteCycle();
    if (afterCycle)
      afterCycle(afterCycleCtx);

    bool newFrame = false;
    if ((nuonEnv.loopCycles % 500) == 0)
    {
      now = useconds_since_start();

      if (nuonEnv.timer_rate[0] > 0)
      {
        if (now >= lastTime0 + nuonEnv.timer_rate[0])
        {
          nuonEnv.ScheduleInterrupt(INT_SYSTIMER0);
          lastTime0 = now;
        }
      }
      else lastTime0 = now;

      if (nuonEnv.timer_rate[1] > 0)
      {
        if (now >= lastTime1 + nuonEnv.timer_rate[1])
        {
          nuonEnv.ScheduleInterrupt(INT_SYSTIMER1);
          lastTime1 = now;
        }
      }
      else lastTime1 = now;

      // sysTimer2 (User): keeps to its schedule, as in the frontends
      if (nuonEnv.timer_rate[3] > 0)
      {
        if (now >= lastTime4 + nuonEnv.timer_rate[3])
        {
          nuonEnv.ScheduleInterrupt(INT_SYSTIMER2);
          lastTime4 += nuonEnv.timer_rate[3];
          if (now - lastTime4 > 50000)
            lastTime4 = now;
        }
      }
      else lastTime4 = now;

      if (nuonEnv.timer_rate[2] > 0)
      {
        if (now >= lastTime2 + nuonEnv.timer_rate[2])
        {
          nuonEnv.OnVideoField();
          lastTime2 = now;
        }
      }
      else lastTime2 = now;

      const uint64 audioIntervalUs = nuonEnv.AudioPeriodIntervalUs();
      if (audioIntervalUs > 0)
      {
        if ((now >= lastTime3 + audioIntervalUs) && nuonEnv.AudioPeriodRequested() && nuonEnv.TryPushAudioPeriod(!audioOut))
        {
          lastTime3 += audioIntervalUs;
          if (now - lastTime3 >= audioIntervalUs)
            lastTime3 = now;
          if (audioOut)
          {
            const uint32 drained = nuonEnv.DrainAudioRing(audioScratch, (uint32)(sizeof(audioScratch) / sizeof(audioScratch[0]) / 2));
            audioOut(audioCtx, audioScratch, drained, now, nuonEnv.nuonAudioPlaybackRate);
          }
        }
      }
      else lastTime3 = now;

      // Programs that play from the sample interrupt (libSYNTH) get their audio fetched on its own schedule
      nuonEnv.PumpSampleAudio(now);
      if (audioOut && nuonEnv.IsSampleAudioActive())
      {
        const uint32 drained = nuonEnv.DrainAudioRing(audioScratch, (uint32)(sizeof(audioScratch) / sizeof(audioScratch[0]) / 2));
        audioOut(audioCtx, audioScratch, drained, now, nuonEnv.nuonAudioPlaybackRate);
      }

      // A DVD player's presentation engine puts its audio into the host ring itself, as it plays it
      // (pe_loader.cpp): with audioOut, take it from there. Its samples follow on from the last ones,
      // unless they come more than PE_AUDIO_RESYNC_US after them (the PE stopped playing)
      if (audioOut && nuonEnv.bPEPump)
      {
        const uint32 drained = nuonEnv.DrainAudioRing(audioScratch, (uint32)(sizeof(audioScratch) / sizeof(audioScratch[0]) / 2));
        const uint32 rate = nuonEnv.nuonAudioPlaybackRate;
        if (drained && rate)
        {
          if (peAudioUs + PE_AUDIO_RESYNC_US < now || peAudioUs > now + PE_AUDIO_RESYNC_US)
            peAudioUs = now;
          audioOut(audioCtx, audioScratch, drained, peAudioUs, rate);
          peAudioUs += (uint64)drained * 1000000 / rate;
        }
      }

      if (now >= nextFrameUs)
      {
        frame++;
        nextFrameUs += FRAME_US;
        newFrame = true;
      }
    }

    nuonEnv.TriggerScheduledInterrupts();

    if (nuonEnv.trigger_render_video)
    {
      nuonEnv.trigger_render_video = false;
      fields++;
    }

    Result stop = FRAME;
    if (run && !*run)
      stop = BREAKPOINT;
    else if (stopWhenHalted && !((nuonEnv.mpe[0].mpectl | nuonEnv.mpe[1].mpectl | nuonEnv.mpe[2].mpectl | nuonEnv.mpe[3].mpectl) & MPECTRL_MPEGO))
      stop = HALTED;

    if (newFrame)
    {
      pending = stop;
      return FRAME;
    }
    if (stop != FRAME)
      return stop;
  }
}
