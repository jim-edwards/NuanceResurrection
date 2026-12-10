// NuanceMain implementation for Linux
#ifndef _WIN32

#include "basetypes.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <GL/glew.h>
#include <GL/gl.h>
#include <mutex>
#include <unistd.h>
#include <sys/stat.h>

#include "byteswap.h"
#include "Utility.h"
#include "comm.h"
#include "GLWindow.h"
#include "audio.h"
#include "mpe.h"
#include "NuonEnvironment.h"
#include "NuonMemoryMap.h"
#include "NuanceRes.h"
#include "joystick.h"
#include "video.h"
#include "ExecuteMEM.h"
#include "timer.h"
#include "Bios.h"
#include "NuanceUI.h"
#include "archive.h"
#include "FrameLoop.h"
#include "InputManager.h"
#include "InputScript.h"
#include "liveaudio.h"
#include "SaveState.h"

NuonEnvironment nuonEnv;

extern ControllerData *controller;
extern std::mutex gfx_lock;
extern VidChannel structMainChannel, structOverlayChannel;
extern bool bOverlayChannelActive, bMainChannelActive;
extern vidTexInfo videoTexInfo;

extern void SDL2_SwapWindow();

bool bQuit = false;
bool bRun = false;
std::string g_ISOPath;          // path to mounted ISO (for reading data files)
std::string g_ISOPrefix;        // NUON directory name inside ISO (e.g. "NUON")
std::string g_LastLoadedPath;   // original argv path (for Reset → re-Load same game)
static bool load4firsttime = true;

GLWindow display;

static bool GetMPERunStatus(const uint32 which)
{
  return (nuonEnv.mpe[which & 0x03].mpectl & MPECTRL_MPEGO) != 0;
}

static void SetMPERunStatus(const uint32 which, const bool run)
{
  if(run)
    nuonEnv.mpe[which & 0x03].mpectl |= MPECTRL_MPEGO;
  else
    nuonEnv.mpe[which & 0x03].mpectl &= ~MPECTRL_MPEGO;
}

static void ExecuteSingleStep()
{
  nuonEnv.mpe[3].ExecuteSingleStep();
  nuonEnv.mpe[2].ExecuteSingleStep();
  nuonEnv.mpe[1].ExecuteSingleStep();
  nuonEnv.mpe[0].ExecuteSingleStep();
  if(nuonEnv.pendingCommRequests)
    DoCommBusController();
}

void StopEmulation(int mpeIndex)
{
  bRun = false;
}

bool OnDisplayPaint(WPARAM, LPARAM)
{
  if(bRun)
    RenderVideo(display.clientWidth, display.clientHeight);
  else
    glClear(GL_COLOR_BUFFER_BIT);

  // ImGui overlay (status panel etc.) draws on top of the game scene
  // before the buffer is presented.
  NuanceUI_Render();

  SDL2_SwapWindow();
  return true;
}

// NuanceUI_TogglePause defined in NuanceUI.cpp

bool OnDisplayResize(uint16 width, uint16 height)
{
  glViewport(0, 0, width, height);
  glMatrixMode(GL_PROJECTION);
  glLoadIdentity();
  glOrtho(0.0, 1.0, 0.0, 1.0, -1.0, 1.0);
  glMatrixMode(GL_MODELVIEW);
  glLoadIdentity();
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_ALPHA_TEST);
  glDisable(GL_LIGHTING);
  glDisable(GL_FOG);
  glClear(GL_COLOR_BUFFER_BIT);
  OnDisplayPaint(0, 0);
  return false;
}

// --record FILE / --play FILE: run nuance-cli's frame loop (FrameLoop.h) with deterministic timing, paced to
// real time, and write the controller 1 input played as a script (InputScript.h), or play one. The input
// changes only between frames, so a recording plays back the same in nuance-cli (with the same
// --cycles-per-us and JIT setting). Print Screen adds a shot line to a recording. A recording or playback
// covers the game given on the command line; loading another one ends it
static bool frameMode = false;
static FrameLoop frameLoop;
static ScriptRecorder recorder;
static ScriptPlayer player;
static bool playing = false;
static uint16 liveButtons = 0; // controller 1 as the player holds it, for the next frame
static std::vector<uint8> liveRemoteKeys; // keys of the DVD player's remote pressed, for the next frame
static uint32 recordShots = 0;

void RecordShotMarker()
{
  if (!recorder.IsOpen())
    return;
  const std::string name = "shot" + std::to_string(++recordShots);
  recorder.Shot(frameLoop.frame, name);
  fprintf(stderr, "recorded %s at frame %llu\n", name.c_str(), (unsigned long long)frameLoop.frame);
}

static void ApplyControllerState(const unsigned int controllerIdx, const uint16 buttons)
{
  if (frameMode)
  {
    if (controllerIdx == 1) // nuance-cli plays controller 1; FrameInput() hands it to the game
      liveButtons = buttons;
    return;
  }
  if (controller)
  {
    controller[controllerIdx].buttons = SwapBytes(buttons);
    controller[controllerIdx].d1.xAxis = g_joyAnalogX;
    controller[controllerIdx].d2.yAxis = g_joyAnalogY;
  }
}

// Controller 1 for the frame that begins now
static void FrameInput()
{
  if (playing)
  {
    const bool more = player.Frame(frameLoop.frame, [](const std::string &name) {
      fprintf(stderr, "frame %llu: shot %s\n", (unsigned long long)frameLoop.frame, name.c_str());
    });
    if (controller)
      player.Apply(controller[1]);
    if (!more || player.Done())
    {
      fprintf(stderr, "frame %llu: end of the script, your controller from the next frame on\n", (unsigned long long)frameLoop.frame);
      playing = false;
    }
    return;
  }
  const int8 x = g_joyAnalogX, y = g_joyAnalogY;
  recorder.Frame(frameLoop.frame, liveButtons, x, y);
  for (const uint8 key : liveRemoteKeys)
  {
    recorder.Remote(frameLoop.frame, key);
    RemotePress(key);
  }
  liveRemoteKeys.clear();
  if (controller)
  {
    controller[1].buttons = SwapBytes(liveButtons);
    controller[1].d1.xAxis = x;
    controller[1].d2.yAxis = y;
  }
}

// Save states (SaveState.h): Shift+F5 saves to the state file, Shift+F7 loads it; --state-file names it
// (default: the game's name with .state, in the working directory) and --load-state loads one at start.
// In frame mode they hold the frame loop too, so frames go on from the state's
static std::string stateFile;

void SaveQuickState()
{
  if (load4firsttime)
    return;
  std::string error;
  if (!SaveStateFile(stateFile, frameMode ? &frameLoop : nullptr, error))
    fprintf(stderr, "%s\n", error.c_str());
  else
  {
    fprintf(stderr, "state saved to %s\n", stateFile.c_str());
    if (recorder.IsOpen())
      recorder.Comment("frame " + std::to_string(frameLoop.frame) + ": state saved to " + stateFile);
  }
}

static bool LoadState(const std::string &file)
{
  std::string error;
  if (!LoadStateFile(file, frameMode ? &frameLoop : nullptr, error))
  {
    fprintf(stderr, "%s\n", error.c_str());
    return false;
  }
  fprintf(stderr, "state loaded from %s\n", file.c_str());
  return true;
}

void LoadQuickState()
{
  if (load4firsttime)
    return;
  if (!LoadState(stateFile))
    return;
  // The frames jump, so a recording or playback that was going on doesn't fit any more
  if (recorder.IsOpen())
  {
    recorder.Comment("state loaded from " + stateFile + ": recording stopped");
    recorder.Close();
    fprintf(stderr, "recording stopped: a state was loaded\n");
  }
  if (playing)
  {
    playing = false;
    fprintf(stderr, "playback stopped: a state was loaded\n");
  }
}

static uint64 HostMicroseconds()
{
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64)ts.tv_sec * 1000000ull + (uint64)ts.tv_nsec / 1000;
}

static void Run()
{
  uint32 bpAddr = 0;
  FILE* inFile;
  if (fopen_s(&inFile, "breakpoint.txt", "r") == 0) {
    fscanf(inFile, "%x", &bpAddr);
    fclose(inFile);
  }
  for (int i = 0; i < 4; i++)
    nuonEnv.mpe[i].breakpointAddress = bpAddr;
  bRun = true;
}

bool Load(const char* file)
{
  if (!file) return false;
  g_LastLoadedPath = file;   // remember for Reset → re-Load

  const std::string actualFile = ResolveGameFile(file);
  if (actualFile.empty()) {
    fprintf(stderr, "Cannot resolve / extract: %s\n", file);
    return false;
  }

  static bool s_loadedOnce = false;
  if (s_loadedOnce)
  {
    nuonEnv.ResetForReload();
    // A reload doesn't start from scratch like the command line does, so it wouldn't play back the same
    if (recorder.IsOpen())
    {
      recorder.Comment(std::string("loaded ") + file + ": recording stopped");
      recorder.Close();
      fprintf(stderr, "recording stopped: it covers the game given on the command line\n");
    }
    if (playing)
    {
      playing = false;
      fprintf(stderr, "playback stopped: it covers the game given on the command line\n");
    }
  }

  // Try loading as NUONROM-DISK/Bles first, then as raw COFF
  bool bSuccess = nuonEnv.mpe[3].LoadNuonRomFile(actualFile.c_str());
  if (!bSuccess) {
    bSuccess = nuonEnv.mpe[3].LoadCoffFile(actualFile.c_str());
    if (!bSuccess) {
      fprintf(stderr, "Cannot open file or Invalid COFF/NUONROM-DISK/Bles file: %s\n", actualFile.c_str());
      return false;
    }
  }
  fprintf(stderr, "Loaded successfully: %s\n", actualFile.c_str());

  if (bSuccess) {
    nuonEnv.SetDVDBaseFromFileName(actualFile.c_str());
    nuonEnv.mpe[3].Go();
    s_loadedOnce = true;
    Run();
    if (frameMode)
      frameLoop.Start();
    return true;
  }
  return false;
}

int main(int argc, char* argv[])
{
#ifdef USE_ASMJIT
  extern bool asmjit_selftest();
  asmjit_selftest();
#endif

  const char* game = nullptr;
  const char* recordPath = nullptr;
  const char* playPath = nullptr;
  uint32 cyclesPerUs = 20;
  bool noJit = false;
  const char* loadStatePath = nullptr;
  for (int i = 1; i < argc; i++)
  {
    if (!strcmp(argv[i], "--record") && i + 1 < argc)
      recordPath = argv[++i];
    else if (!strcmp(argv[i], "--play") && i + 1 < argc)
      playPath = argv[++i];
    else if (!strcmp(argv[i], "--cycles-per-us") && i + 1 < argc)
      cyclesPerUs = (uint32)strtoul(argv[++i], nullptr, 0);
    else if (!strcmp(argv[i], "--no-jit"))
      noJit = true;
    else if (!strcmp(argv[i], "--state-file") && i + 1 < argc)
      stateFile = argv[++i];
    else if (!strcmp(argv[i], "--load-state") && i + 1 < argc)
      loadStatePath = argv[++i];
    else
      game = argv[i];
  }
  frameMode = (recordPath || playPath) && game;
  if (frameMode)
  {
    // the remote's keys, like the controller, change between frames
    remoteKeyHook = [](const uint8 key) { liveRemoteKeys.push_back(key); };
    SetDeterministicTiming(cyclesPerUs);
    frameLoop.stopWhenHalted = false;
    frameLoop.run = &bRun;
  }

  init_supported_CPU_extensions();

  GenerateMirrorLookupTable();
  GenerateSaturateColorTables();

  nuonEnv.Init();
  if (noJit)
    nuonEnv.compilerOptions.bAllowCompile = false;

  if (frameMode && playPath)
  {
    if (!LoadInputScript(playPath, player.events))
      return 1;
    playing = true;
  }
  if (frameMode && recordPath && !playing)
  {
    if (!recorder.Open(recordPath, game))
      fprintf(stderr, "Cannot write %s\n", recordPath);
    else
      recorder.Comment("nuance-cli --cycles-per-us " + std::to_string(cyclesPerUs) +
        (nuonEnv.compilerOptions.bAllowCompile ? "" : " --no-jit") + " plays it the same way");
  }

  display.applyControllerState = ApplyControllerState;
  display.resizeHandler = OnDisplayResize;
  display.paintHandler = OnDisplayPaint;
  bVideoKeep4x3 = nuonEnv.bLockAspect4x3; // picture only; the window itself isn't locked here

  display.Create();

  // Initialize OpenGL viewport
  OnDisplayResize(display.clientWidth, display.clientHeight);

  if (game && stateFile.empty())
  {
    std::string name = game;
    while (!name.empty() && name.back() == '/')
      name.pop_back();
    name = name.substr(name.find_last_of('/') + 1);
    if (name.find('.') != std::string::npos && name.find('.') != 0)
      name = name.substr(0, name.find_last_of('.'));
    stateFile = name + ".state";
  }

  if (game) {
    if (Load(game))
    {
      load4firsttime = false;
      if (loadStatePath && LoadState(loadStatePath) && playing)
        player.SkipTo(frameLoop.frame); // its input up to there is in the state
    }
  } else {
    printf("Usage: nuance [--record script.txt | --play script.txt] [--cycles-per-us N] [--no-jit]\n");
    printf("              [--state-file FILE] [--load-state FILE] <rom_file>\n");
    printf("  Supported formats: .run, .cd, .nuon, .cof, .iso, .img, .zip, .7z, .chd\n");
  }

  nuonEnv.videoDisplayCycleCount = 0;
  nuonEnv.MPE3wait_fieldCounter = 0;

  // Frame mode: one frame at a time, at most at real time (slower if the host can't keep up)
  uint64 paceStart = HostMicroseconds(), paceFrame = 0, shownFields = 0;
  uint64 titleTime = paceStart, titleCycles = nuonEnv.loopCycles, titleFields = 0;
  int titleKcs = 0, titleFps = 0;
  while (frameMode && !bQuit)
  {
    display.MessagePump();
    if (!bRun)
    {
      OnDisplayPaint(0, 0);
      usleep(16000);
      paceStart = HostMicroseconds();
      paceFrame = frameLoop.frame;
      continue;
    }
    if (frameLoop.RunFrame() != FrameLoop::FRAME)
      continue; // a breakpoint stopped it (bRun is false now)
    FrameInput();

    if (frameLoop.fields != shownFields)
    {
      shownFields = frameLoop.fields;
      const uint64 t = HostMicroseconds();
      if (t - titleTime >= 1000000)
      {
        titleKcs = (int)((nuonEnv.loopCycles - titleCycles) * 1000 / (t - titleTime));
        titleFps = (int)((frameLoop.fields - titleFields) * 1000000 / (t - titleTime));
        titleTime = t;
        titleCycles = nuonEnv.loopCycles;
        titleFields = frameLoop.fields;
      }
      NuanceUI_UpdateTitle(titleKcs, titleFps);
      OnDisplayPaint(0, 0);
    }

    const uint64 target = paceStart + (frameLoop.frame - paceFrame) * FrameLoop::FRAME_US, now = HostMicroseconds();
    if (now < target)
      usleep((useconds_t)(target - now));
    else if (now - target > 100000) // behind by more than a few frames: don't rush to catch up
    {
      paceStart = now;
      paceFrame = frameLoop.frame;
    }
  }

  while (!bQuit)
  {
    display.MessagePump();

    uint64 cycles = 0;
    while (bRun && !nuonEnv.trigger_render_video)
    {
      cycles++;

      nuonEnv.ExecuteCycle();

      if ((cycles % 500) == 0)
      {
        static uint64 last_time0 = useconds_since_start();
        static uint64 last_time1 = useconds_since_start();
        static uint64 last_time2 = useconds_since_start();
        static uint64 last_time3 = useconds_since_start();
        static uint64 last_time4 = useconds_since_start();
        const uint64 new_time = useconds_since_start();

        if (nuonEnv.timer_rate[0] > 0) {
          if (new_time >= last_time0 + (uint64)nuonEnv.timer_rate[0]) {
            nuonEnv.ScheduleInterrupt(INT_SYSTIMER0);
            last_time0 = new_time;
          }
        } else last_time0 = new_time;

        if (nuonEnv.timer_rate[1] > 0) {
          if (new_time >= last_time1 + (uint64)nuonEnv.timer_rate[1]) {
            nuonEnv.ScheduleInterrupt(INT_SYSTIMER1);
            last_time1 = new_time;
          }
        } else last_time1 = new_time;

        // sysTimer2 (User)
        if (nuonEnv.timer_rate[3] > 0) {
          if (new_time >= last_time4 + (uint64)nuonEnv.timer_rate[3]) {
            nuonEnv.ScheduleInterrupt(INT_SYSTIMER2);
            last_time4 += (uint64)nuonEnv.timer_rate[3];
            if (new_time - last_time4 > 50000)
              last_time4 = new_time;
          }
        } else last_time4 = new_time;

        if (nuonEnv.timer_rate[2] > 0) {
          if (new_time >= last_time2 + (uint64)nuonEnv.timer_rate[2]) {
            nuonEnv.OnVideoField();
            LiveAudio_Poll();   // live audio injection mailbox (liveaudio.h)
            last_time2 = new_time;
          }
        } else last_time2 = new_time;

        // audTimer - push one Nuon audio period into the host audio ring (byte-swapped), advance the
        // DMA half pointer, fire INT_AUDIO. Ring full -> skip this iteration
        if (nuonEnv.timer_rate[2] > 0) {
          if ((new_time >= last_time3 + (uint64)nuonEnv.timer_rate[2]) && nuonEnv.AudioPeriodRequested()) {
            if (nuonEnv.TryPushAudioPeriod())
              last_time3 = new_time;
          }
        } else last_time3 = new_time;

        nuonEnv.PumpSampleAudio(new_time);
      }

      nuonEnv.TriggerScheduledInterrupts();
    }

    if (nuonEnv.trigger_render_video)
    {
      static uint64 old_time = 0;
      static uint64 old_acc_time = 0;
      static int acc_kcs = 0;
      static uint64 acc_cycles = 0;
      acc_cycles += cycles;

      const uint64 new_time = useconds_since_start();
      if (new_time - old_acc_time > 2000000) {
        acc_kcs = (int)(acc_cycles * 1000 / (double)(new_time - old_acc_time));
        acc_cycles = 0;
        old_acc_time = new_time;
      }
      int fps = (old_time != 0) ? (int)(1000000.0 / (double)(new_time - old_time)) : 0;
      old_time = new_time;

      NuanceUI_UpdateTitle(acc_kcs, fps);
      OnDisplayPaint(0, 0);
      nuonEnv.trigger_render_video = false;
    }
    else if (!bRun)
    {
      OnDisplayPaint(0, 0);
      usleep(16000);
    }
  }

  VideoCleanup();
  display.CleanUp();
  CleanupArchives();

  return 0;
}

#endif // !_WIN32
