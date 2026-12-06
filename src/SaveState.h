#ifndef SaveStateH
#define SaveStateH

#include "basetypes.h"
#include <cstring>
#include <string>
#include <vector>

// Save states: the whole emulated machine (MPE registers and memories, main and system RAM, flash, the
// BIOS's memory allocator, media requests and open files, video setup, comm bus and timing state) as it is
// between two emulation loop iterations, to carry on from there later in the same or another frontend.
// The JIT's and interpreter's code caches aren't saved: they fill again. Open media files are kept by their
// names inside the disc, so a state goes with the game it was saved from, wherever that game is loaded from.
//
// Each part of the machine writes its own section, which starts with a four-character tag and its size,
// so that a reader stops at the first one that doesn't fit instead of loading garbage.

class StateWriter
{
public:
  std::vector<uint8> data;

  void Bytes(const void *p, const size_t n)
  {
    const uint8 *b = (const uint8 *)p;
    data.insert(data.end(), b, b + n);
  }
  template <typename T> void Value(const T &v) { Bytes(&v, sizeof(v)); }
  void String(const std::string &s)
  {
    Value((uint32)s.size());
    Bytes(s.data(), s.size());
  }

  // Sections: Begin("MPE0") ... End()
  void Begin(const char tag[5])
  {
    Bytes(tag, 4);
    sectionStart = data.size();
    Value((uint32)0); // size, set by End()
  }
  void End()
  {
    const uint32 size = (uint32)(data.size() - sectionStart - 4);
    memcpy(&data[sectionStart], &size, 4);
  }

private:
  size_t sectionStart = 0;
};

class StateReader
{
public:
  StateReader(const uint8 *p, const size_t n) : pos(p), end(p + n) {}

  bool ok = true;
  std::string error;

  bool Bytes(void *p, const size_t n)
  {
    if (!ok || (size_t)(end - pos) < n)
      return Fail("the state ends early");
    memcpy(p, pos, n);
    pos += n;
    return true;
  }
  template <typename T> bool Value(T &v) { return Bytes(&v, sizeof(v)); }
  bool String(std::string &s)
  {
    uint32 n = 0;
    if (!Value(n) || (size_t)(end - pos) < n)
      return Fail("the state ends early");
    s.assign((const char *)pos, n);
    pos += n;
    return true;
  }

  bool Begin(const char tag[5])
  {
    char t[4];
    uint32 size = 0;
    if (!Bytes(t, 4) || !Value(size))
      return false;
    if (memcmp(t, tag, 4))
      return Fail(std::string("expected section ") + tag + ", found " + std::string(t, 4));
    sectionEnd = pos + size;
    if (sectionEnd > end)
      return Fail(std::string("section ") + tag + " ends early");
    sectionTag = tag;
    return true;
  }
  bool End()
  {
    if (ok && pos != sectionEnd)
      return Fail("section " + sectionTag + " has a different size than this build writes");
    return ok;
  }
  bool AtEnd() const { return pos == end; }

  bool Fail(const std::string &why)
  {
    if (ok)
      error = why;
    ok = false;
    return false;
  }

private:
  const uint8 *pos, *end;
  const uint8 *sectionEnd = nullptr;
  std::string sectionTag;
};

class FrameLoop;

// The JIT's code caches aren't part of a state, and what they hold changes how much the MPEs do in a loop
// iteration: loading a state empties them. Saving to a file empties them too, so that a run that goes on
// after a save is the same as one started from that state, which matters with deterministic timing
// (input scripts, tests). Without the JIT a save changes nothing.

// Saves the machine, and the frame loop's timing if the frontend runs one, to a file (compressed)
bool SaveStateFile(const std::string &file, const FrameLoop *loop, std::string &error);
// Loads one: the game it was saved from must be loaded, as the state holds the machine but not the disc
bool LoadStateFile(const std::string &file, FrameLoop *loop, std::string &error);

// The same in memory, as in a file (packed: some MB instead of some 50) or not. emptyCaches as for a file;
// a frontend that saves states all the time (libretro's rewind) wouldn't want it. A packed state needs at
// most SaveStatePackedBound() bytes, unless the media requests or the BIOS allocator grow a lot
bool SaveStatePacked(std::vector<uint8> &out, const FrameLoop *loop, const bool emptyCaches, std::string &error);
bool LoadStatePacked(const uint8 *data, const size_t size, FrameLoop *loop, std::string &error);
size_t SaveStatePackedBound();
void SaveStateToBuffer(std::vector<uint8> &out, const FrameLoop *loop, const bool emptyCaches);
bool LoadStateFromBuffer(const uint8 *data, const size_t size, FrameLoop *loop, std::string &error);

// The parts of the machine that live in other files
void MediaSaveState(StateWriter &w);
bool MediaLoadState(StateReader &r);
void FileSaveState(StateWriter &w);
bool FileLoadState(StateReader &r);
void CommSaveState(StateWriter &w);
bool CommLoadState(StateReader &r);
void SyscallSaveState(StateWriter &w);
bool SyscallLoadState(StateReader &r);
void VideoSaveState(StateWriter &w);
bool VideoLoadState(StateReader &r);

#endif
