#include "basetypes.h"
#include "SaveState.h"
#include <cstdio>
#include "miniz.h"
#include "Bios.h"
#include "FlashEEPROM.h"
#include "FrameLoop.h"
#include "joystick.h"
#include "MemoryManager.h"
#include "mpe.h"
#include "NuonEnvironment.h"
#include "NuonMemoryManager.h"
#include "NuonMemoryMap.h"

extern NuonEnvironment nuonEnv;
extern ControllerData *controller;
extern uint32 mpeFlags[4];

// The file: this magic, the version of the contents, their size, then the contents deflated. A change to
// what is saved gets a new version, as old states can't be read then
static const char STATE_MAGIC[8] = {'N', 'U', 'A', 'N', 'C', 'E', 'S', 'T'};
static constexpr uint32 STATE_VERSION = 1;

// Section helpers: the same list of fields for writing and reading
#define STATE_FIELD(x) io(&(x), sizeof(x))

template <typename IO> static void MPEFields(MPE &m, IO io)
{
  STATE_FIELD(m.reg_union);
  STATE_FIELD(m.tempreg_union);
  STATE_FIELD(m.mpectl); STATE_FIELD(m.excepsrc); STATE_FIELD(m.excepclr); STATE_FIELD(m.excephalten);
  STATE_FIELD(m.pcfetch); STATE_FIELD(m.pcroute); STATE_FIELD(m.pcexec);
  STATE_FIELD(m.intvec1); STATE_FIELD(m.intvec2); STATE_FIELD(m.intsrc); STATE_FIELD(m.intclr); STATE_FIELD(m.intctl);
  STATE_FIELD(m.inten1); STATE_FIELD(m.inten1set); STATE_FIELD(m.inten1clr); STATE_FIELD(m.inten2sel);
  STATE_FIELD(m.xybase); STATE_FIELD(m.uvbase); STATE_FIELD(m.linpixctl); STATE_FIELD(m.clutbase); STATE_FIELD(m.sp);
  STATE_FIELD(m.dabreak); STATE_FIELD(m.odmactl); STATE_FIELD(m.odmacptr); STATE_FIELD(m.mdmactl); STATE_FIELD(m.mdmacptr);
  STATE_FIELD(m.comminfo); STATE_FIELD(m.commctl); STATE_FIELD(m.commxmit); STATE_FIELD(m.commrecv);
  STATE_FIELD(m.configa); STATE_FIELD(m.configb); STATE_FIELD(m.dcachectl); STATE_FIELD(m.icachectl);
  STATE_FIELD(m.vdmactla); STATE_FIELD(m.vdmactlb); STATE_FIELD(m.vdmaptra); STATE_FIELD(m.vdmaptrb);
  STATE_FIELD(m.dtrom);
  STATE_FIELD(m.pcfetchnext); STATE_FIELD(m.ecuSkipCounter); STATE_FIELD(m.cycleCounter);
  STATE_FIELD(m.overlayMask); STATE_FIELD(m.interpretNextPacket);
  STATE_FIELD(m.bInterpretedBranchTaken); STATE_FIELD(m.nuances_use_tempreg_union);
  STATE_FIELD(m.ba_reg_offset); STATE_FIELD(m.ba_control); STATE_FIELD(m.ba_mipped_xoffset);
}

// pNuonAudioBuffer as a NUON address
static uint32 AudioBufferAddress()
{
  const uint8 *p = nuonEnv.pNuonAudioBuffer;
  if (p >= nuonEnv.mainBusDRAM && p < nuonEnv.mainBusDRAM + MAIN_BUS_SIZE)
    return MAIN_BUS_BASE + (uint32)(p - nuonEnv.mainBusDRAM);
  if (p >= nuonEnv.systemBusDRAM && p < nuonEnv.systemBusDRAM + SYSTEM_BUS_SIZE)
    return SYSTEM_BUS_BASE + (uint32)(p - nuonEnv.systemBusDRAM);
  return 0;
}

void NuonEnvironment::SampleAudioSaveState(StateWriter &w) const
{
  w.Value(sampleAudioStart); w.Value(sampleAudioFetches); w.Value(sampleAudioLastCall); w.Value(sampleAudioRunTime);
}

void NuonEnvironment::SampleAudioLoadState(StateReader &r)
{
  r.Value(sampleAudioStart); r.Value(sampleAudioFetches); r.Value(sampleAudioLastCall); r.Value(sampleAudioRunTime);
}

static uint8 *AudioBufferPointer(const uint32 a)
{
  if (a >= MAIN_BUS_BASE && a < MAIN_BUS_BASE + MAIN_BUS_SIZE)
    return nuonEnv.mainBusDRAM + (a - MAIN_BUS_BASE);
  if (a >= SYSTEM_BUS_BASE && a < SYSTEM_BUS_BASE + SYSTEM_BUS_SIZE)
    return nuonEnv.systemBusDRAM + (a - SYSTEM_BUS_BASE);
  return nullptr;
}

template <typename IO> static void EnvFields(IO io)
{
  NuonEnvironment &e = nuonEnv;
  STATE_FIELD(e.cycleCounter); STATE_FIELD(e.loopCycles); STATE_FIELD(e.pendingCommRequests);
  STATE_FIELD(e.mainChannelUpperLimit); STATE_FIELD(e.mainChannelLowerLimit);
  STATE_FIELD(e.overlayChannelUpperLimit); STATE_FIELD(e.overlayChannelLowerLimit);
  STATE_FIELD(e.nuonAudioChannelMode); STATE_FIELD(e.oldNuonAudioChannelMode); STATE_FIELD(e.nuonAudioBufferSize);
  STATE_FIELD(e.nuonAudioPlaybackRate);
  STATE_FIELD(e.bInterlaced); STATE_FIELD(e.bProcessorStartStopChange); STATE_FIELD(e.whichAudioInterrupt);
  STATE_FIELD(e.sampleAudioOffset); // videoDisplayCycleCount: nothing reads it
  STATE_FIELD(e.MPE3wait_fieldCounter); STATE_FIELD(e.timer_rate); STATE_FIELD(e.schedule_intsrc);
  bool render = e.trigger_render_video;
  STATE_FIELD(render);
  e.trigger_render_video = render;
}

void FlashEEPROM::SaveState(StateWriter &w) const
{
  w.Value(eepromSize); w.Bytes(eeprom, sizeof(eeprom)); w.Value(state); w.Value(errorState);
  w.Value(mode); w.Value(errorMode); w.Bytes(sectorLockStatus, sizeof(sectorLockStatus));
}

bool FlashEEPROM::LoadState(StateReader &r)
{
  r.Value(eepromSize); r.Bytes(eeprom, sizeof(eeprom)); r.Value(state); r.Value(errorState);
  r.Value(mode); r.Value(errorMode); r.Bytes(sectorLockStatus, sizeof(sectorLockStatus));
  return r.ok;
}

void MemoryManager::SaveState(StateWriter &w) const
{
  w.Value((uint32)freeBlockVector.size());
  w.Bytes(freeBlockVector.data(), freeBlockVector.size() * sizeof(FreeMemoryBlock));
  w.Value((uint32)allocatedBlockVector.size());
  w.Bytes(allocatedBlockVector.data(), allocatedBlockVector.size() * sizeof(AllocatedMemoryBlock));
}

bool MemoryManager::LoadState(StateReader &r)
{
  uint32 n = 0;
  if (!r.Value(n) || n > 0x100000)
    return r.Fail("bad memory allocator blocks");
  freeBlockVector.resize(n);
  r.Bytes(freeBlockVector.data(), n * sizeof(FreeMemoryBlock));
  if (!r.Value(n) || n > 0x100000)
    return r.Fail("bad memory allocator blocks");
  allocatedBlockVector.resize(n);
  r.Bytes(allocatedBlockVector.data(), n * sizeof(AllocatedMemoryBlock));
  return r.ok;
}

void NuonMemoryManager::SaveState(StateWriter &w) const
{
  mainBusMemoryManager.SaveState(w);
  otherBusMemoryManager.SaveState(w);
}

bool NuonMemoryManager::LoadState(StateReader &r)
{
  return mainBusMemoryManager.LoadState(r) && otherBusMemoryManager.LoadState(r);
}

void FrameLoop::SaveState(StateWriter &w) const
{
  w.Value(frame); w.Value(fields); w.Value(nextFrameUs); w.Value(now);
  w.Value(lastTime0); w.Value(lastTime1); w.Value(lastTime2); w.Value(lastTime3); w.Value(lastTime4); w.Value(pending);
}

bool FrameLoop::LoadState(StateReader &r)
{
  r.Value(frame); r.Value(fields); r.Value(nextFrameUs); r.Value(now);
  r.Value(lastTime0); r.Value(lastTime1); r.Value(lastTime2); r.Value(lastTime3); r.Value(lastTime4); r.Value(pending);
  return r.ok;
}

// The JIT compiles a packet after the interpreter has run it a few times, so how much an MPE does in a loop
// iteration depends on what its code caches hold. They aren't saved: loading a state empties them, and so
// does saving one when asked, so that a run that goes on after a save is the same as one started from it
static void EmptyCodeCaches()
{
  for (int i = 0; i < 4; i++)
  {
    MPE &m = nuonEnv.mpe[i];
    m.instructionCache->Invalidate();
    m.nativeCodeCache.Flush();
    m.overlayManager.Reset();
    m.invalidateRegionStart = MPE_IRAM_BASE;
    m.invalidateRegionEnd = MPE_IRAM_BASE + MPE::overlayLengths[i] - 1;
    m.interpreterInvalidateRegionStart = 0;
    m.interpreterInvalidateRegionEnd = 0xFFFFFFFFU;
    m.bInvalidateInterpreterCache = false;
    m.bInvalidateInstructionCaches = false;
  }
}

void SaveStateToBuffer(std::vector<uint8> &out, const FrameLoop *loop, const bool emptyCaches)
{
  StateWriter w;
  w.Bytes(STATE_MAGIC, sizeof(STATE_MAGIC));
  w.Value(STATE_VERSION);

  w.Begin("ENV ");
  EnvFields([&](void *p, size_t n) { w.Bytes(p, n); });
  nuonEnv.SampleAudioSaveState(w);
  w.Value(AudioBufferAddress());
  w.End();

  w.Begin("RAM ");
  w.Bytes(nuonEnv.mainBusDRAM, MAIN_BUS_SIZE);
  w.Bytes(nuonEnv.systemBusDRAM, SYSTEM_BUS_SIZE);
  w.End();

  w.Begin("FLSH");
  nuonEnv.flashEEPROM.SaveState(w);
  w.End();

  w.Begin("ALOC");
  nuonEnv.nuonMemoryManager.SaveState(w);
  w.Bytes(mpeFlags, sizeof(uint32) * 4);
  w.End();

  for (int i = 0; i < 4; i++)
  {
    const char tag[5] = {'M', 'P', 'E', (char)('0' + i), 0};
    w.Begin(tag);
    MPEFields(nuonEnv.mpe[i], [&](void *p, size_t n) { w.Bytes(p, n); });
    w.End();
  }

  w.Begin("VID ");
  VideoSaveState(w);
  w.Value((uint8)(controller != nullptr));
  w.End();

  w.Begin("MED ");
  MediaSaveState(w);
  w.End();
  w.Begin("FILE");
  FileSaveState(w);
  w.End();
  w.Begin("COMM");
  CommSaveState(w);
  w.End();
  w.Begin("SYSC");
  SyscallSaveState(w);
  w.End();

  w.Begin("LOOP");
  w.Value((uint8)(loop != nullptr));
  if (loop)
    loop->SaveState(w);
  w.End();

  out.swap(w.data);
  if (emptyCaches)
    EmptyCodeCaches();
}

bool LoadStateFromBuffer(const uint8 *data, const size_t size, FrameLoop *loop, std::string &error)
{
  StateReader r(data, size);
  char magic[sizeof(STATE_MAGIC)];
  uint32 version = 0;
  if (!r.Bytes(magic, sizeof(magic)) || memcmp(magic, STATE_MAGIC, sizeof(magic)))
  {
    error = "not a Nuance save state";
    return false;
  }
  if (!r.Value(version) || version != STATE_VERSION)
  {
    error = "a save state of another version (" + std::to_string(version) + ", this build reads " + std::to_string(STATE_VERSION) + ")";
    return false;
  }

  // Everything is read into the machine as it comes: a state that fails half way leaves a mix, so a frontend
  // should reload the game then. The sections check their sizes, so that happens only with a broken file
  uint32 audioBuffer = 0;
  if (r.Begin("ENV "))
  {
    EnvFields([&](void *p, size_t n) { r.Bytes(p, n); });
    nuonEnv.SampleAudioLoadState(r);
    r.Value(audioBuffer);
    r.End();
  }
  if (r.Begin("RAM "))
  {
    r.Bytes(nuonEnv.mainBusDRAM, MAIN_BUS_SIZE);
    r.Bytes(nuonEnv.systemBusDRAM, SYSTEM_BUS_SIZE);
    r.End();
  }
  if (r.Begin("FLSH"))
  {
    nuonEnv.flashEEPROM.LoadState(r);
    r.End();
  }
  if (r.Begin("ALOC"))
  {
    nuonEnv.nuonMemoryManager.LoadState(r);
    r.Bytes(mpeFlags, sizeof(uint32) * 4);
    r.End();
  }
  for (int i = 0; i < 4 && r.ok; i++)
  {
    const char tag[5] = {'M', 'P', 'E', (char)('0' + i), 0};
    if (r.Begin(tag))
    {
      MPEFields(nuonEnv.mpe[i], [&](void *p, size_t n) { r.Bytes(p, n); });
      r.End();
    }
  }
  uint8 hasController = 0;
  if (r.Begin("VID "))
  {
    VideoLoadState(r);
    r.Value(hasController);
    r.End();
  }
  if (r.Begin("MED "))
  {
    MediaLoadState(r);
    r.End();
  }
  if (r.Begin("FILE"))
  {
    FileLoadState(r);
    r.End();
  }
  if (r.Begin("COMM"))
  {
    CommLoadState(r);
    r.End();
  }
  if (r.Begin("SYSC"))
  {
    SyscallLoadState(r);
    r.End();
  }
  uint8 hasLoop = 0;
  if (r.Begin("LOOP"))
  {
    r.Value(hasLoop);
    if (hasLoop && loop)
      loop->LoadState(r);
    else if (hasLoop)
    {
      FrameLoop ignored;
      ignored.LoadState(r);
    }
    r.End();
  }
  if (r.ok && !r.AtEnd())
    r.Fail("more in the state than this build reads");
  if (!r.ok)
  {
    error = r.error;
    return false;
  }

  // What follows from the state: pointers into the machine, empty code caches, the audio ring and device for
  // the restored rate and buffer, and the video output set up afresh
  nuonEnv.pNuonAudioBuffer = AudioBufferPointer(audioBuffer);
  controller = hasController ? (ControllerData *)nuonEnv.GetPointerToMemory(3, CONTROLLER_ADDRESS) : nullptr;
  EmptyCodeCaches();
  nuonEnv.CloseAudio();
  nuonEnv.InitAudio();
  return true;
}

// A packed state: the magic, the version, the sizes of the contents and of their deflated form, then that
static constexpr size_t PACKED_HEADER = sizeof(STATE_MAGIC) + sizeof(uint32) + 2 * sizeof(uint64);
static size_t lastRawSize = 0;

bool SaveStatePacked(std::vector<uint8> &out, const FrameLoop *loop, const bool emptyCaches, std::string &error)
{
  std::vector<uint8> raw;
  SaveStateToBuffer(raw, loop, emptyCaches);
  lastRawSize = raw.size();
  mz_ulong packedSize = mz_compressBound((mz_ulong)raw.size());
  out.resize(PACKED_HEADER + packedSize);
  if (mz_compress2(&out[PACKED_HEADER], &packedSize, raw.data(), (mz_ulong)raw.size(), MZ_BEST_SPEED) != MZ_OK)
  {
    error = "cannot compress the state";
    return false;
  }
  const uint64 rawSize = raw.size(), packed = packedSize;
  memcpy(&out[0], STATE_MAGIC, sizeof(STATE_MAGIC));
  memcpy(&out[sizeof(STATE_MAGIC)], &STATE_VERSION, sizeof(STATE_VERSION));
  memcpy(&out[sizeof(STATE_MAGIC) + sizeof(uint32)], &rawSize, sizeof(rawSize));
  memcpy(&out[sizeof(STATE_MAGIC) + sizeof(uint32) + sizeof(uint64)], &packed, sizeof(packed));
  out.resize(PACKED_HEADER + packedSize);
  return true;
}

size_t SaveStatePackedBound()
{
  if (!lastRawSize)
  {
    std::vector<uint8> raw;
    SaveStateToBuffer(raw, nullptr, false);
    lastRawSize = raw.size();
  }
  // room for media requests and allocator blocks to grow
  return PACKED_HEADER + mz_compressBound((mz_ulong)(lastRawSize + 16 * 1024 * 1024));
}

bool LoadStatePacked(const uint8 *data, const size_t size, FrameLoop *loop, std::string &error)
{
  uint32 version = 0;
  uint64 rawSize = 0, packedSize = 0;
  if (size < PACKED_HEADER || memcmp(data, STATE_MAGIC, sizeof(STATE_MAGIC)))
  {
    error = "not a Nuance save state";
    return false;
  }
  memcpy(&version, data + sizeof(STATE_MAGIC), sizeof(version));
  memcpy(&rawSize, data + sizeof(STATE_MAGIC) + sizeof(uint32), sizeof(rawSize));
  memcpy(&packedSize, data + sizeof(STATE_MAGIC) + sizeof(uint32) + sizeof(uint64), sizeof(packedSize));
  if (version != STATE_VERSION)
  {
    error = "a save state of another version (" + std::to_string(version) + ", this build reads " + std::to_string(STATE_VERSION) + ")";
    return false;
  }
  if (rawSize > 256u * 1024 * 1024 || packedSize > size - PACKED_HEADER)
  {
    error = "a broken save state";
    return false;
  }
  std::vector<uint8> raw((size_t)rawSize);
  mz_ulong rawLen = (mz_ulong)rawSize;
  if (mz_uncompress(raw.data(), &rawLen, data + PACKED_HEADER, (mz_ulong)packedSize) != MZ_OK || rawLen != rawSize)
  {
    error = "a broken save state";
    return false;
  }
  return LoadStateFromBuffer(raw.data(), raw.size(), loop, error);
}

bool SaveStateFile(const std::string &file, const FrameLoop *loop, std::string &error)
{
  std::vector<uint8> packed;
  if (!SaveStatePacked(packed, loop, true, error))
    return false;
  FILE *f = fopen(file.c_str(), "wb");
  if (!f)
  {
    error = "cannot write " + file;
    return false;
  }
  bool ok = fwrite(packed.data(), 1, packed.size(), f) == packed.size();
  ok = (fclose(f) == 0) && ok;
  if (!ok)
    error = "cannot write " + file;
  return ok;
}

bool LoadStateFile(const std::string &file, FrameLoop *loop, std::string &error)
{
  FILE *f = fopen(file.c_str(), "rb");
  if (!f)
  {
    error = "cannot open " + file;
    return false;
  }
  std::vector<uint8> packed;
  uint8 buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    packed.insert(packed.end(), buf, buf + n);
  fclose(f);
  if (!LoadStatePacked(packed.data(), packed.size(), loop, error))
  {
    error = file + ": " + error;
    return false;
  }
  return true;
}
