#ifndef InputScriptH
#define InputScriptH

#include "basetypes.h"
#include <cstdio>
#include "hal_n501.h"
#include <string>
#include <vector>

struct ControllerData;

// Scripts of controller input stamped with frame numbers (1/60 s of emulated time, see FrameLoop.h):
// what nuance-cli --script plays and the Linux standalone's --record writes and --play plays. They drive
// controller 1. One command per line, in any frame order; # starts a comment.
//   <frame> hold <button>...      press and keep holding
//   <frame> release <button>...   let go (release all = every button)
//   <frame> press <button> [n]    hold for n frames (default 2), then release
//   <frame> stick <x> <y>         move the analog stick to x, y (-128..127, right and up positive; 0 0 = centre)
//   <frame> remote <key>          press a key of the DVD player's IR remote once (hal_n501.h: ENTER, MENU, ZOOM...)
//   <frame> shot <name>           a screenshot named <name> (nuance-cli: <out>/<name>.png)
//   <frame> end                   stop here
// Buttons: UP DOWN LEFT RIGHT A B START NUON L R C_UP C_DOWN C_LEFT C_RIGHT (DPAD_UP etc. also work)

struct ScriptEvent
{
  enum Type { HOLD, RELEASE, STICK, REMOTE, SHOT, END } type;
  uint64 frame;
  uint16 buttons;
  int8 x, y;
  std::string name;
};

// Reads a script, sorted by frame (commands of one frame stay in order). Reports errors on stderr
bool LoadInputScript(const std::string &file, std::vector<ScriptEvent> &events);

// Plays a script: call Frame() at the start of each frame, then Apply() to set the controller
class ScriptPlayer
{
public:
  std::vector<ScriptEvent> events;

  // Takes the events up to this frame; shot(name) for each shot. Returns false once an end is reached
  template <typename ShotFn> bool Frame(const uint64 frame, ShotFn shot)
  {
    for (; next < events.size() && events[next].frame <= frame; next++)
    {
      const ScriptEvent &e = events[next];
      switch (e.type)
      {
      case ScriptEvent::HOLD: held |= e.buttons; break;
      case ScriptEvent::RELEASE: held &= ~e.buttons; break;
      case ScriptEvent::STICK: x = e.x; y = e.y; break;
      case ScriptEvent::REMOTE: RemotePress((uint8)e.buttons); break;
      case ScriptEvent::SHOT: shot(e.name); break;
      case ScriptEvent::END: return false;
      }
    }
    return true;
  }
  // Takes the input up to this frame without its shots, for a run that starts from a save state there
  void SkipTo(const uint64 frame)
  {
    Frame(frame, [](const std::string &) {});
  }
  bool Done() const { return next >= events.size(); }
  void Apply(ControllerData &c) const;

  uint16 held = 0;
  int8 x = 0, y = 0;

private:
  size_t next = 0;
};

// Writes what the player does as a script: call Frame() with each frame's controller state, before it
// goes to the game. Only changes are written
class ScriptRecorder
{
public:
  bool Open(const std::string &file, const std::string &game);
  void Close();
  bool IsOpen() const { return f != nullptr; }
  void Frame(const uint64 frame, const uint16 buttons, const int8 x, const int8 y);
  void Shot(const uint64 frame, const std::string &name);
  void Remote(const uint64 frame, const uint8 key);
  void Comment(const std::string &text);

private:
  FILE *f = nullptr;
  uint16 held = 0;
  int8 x = 0, y = 0;
};

#endif
