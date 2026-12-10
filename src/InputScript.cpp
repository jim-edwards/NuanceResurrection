#include "basetypes.h"
#include "InputScript.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include "byteswap.h"
#include "joystick.h"

static const struct { const char *name; uint16 bits; } buttonNames[] = {
  {"UP", CTRLR_DPAD_UP}, {"DOWN", CTRLR_DPAD_DOWN}, {"LEFT", CTRLR_DPAD_LEFT}, {"RIGHT", CTRLR_DPAD_RIGHT},
  {"A", CTRLR_BUTTON_A}, {"B", CTRLR_BUTTON_B}, {"START", CTRLR_BUTTON_START}, {"NUON", CTRLR_BUTTON_NUON},
  {"L", CTRLR_BUTTON_L}, {"R", CTRLR_BUTTON_R},
  {"C_UP", CTRLR_BUTTON_C_UP}, {"C_DOWN", CTRLR_BUTTON_C_DOWN}, {"C_LEFT", CTRLR_BUTTON_C_LEFT}, {"C_RIGHT", CTRLR_BUTTON_C_RIGHT},
};

static bool ButtonFromName(std::string name, uint16 &bits)
{
  std::transform(name.begin(), name.end(), name.begin(), ::toupper);
  if (name.rfind("DPAD_", 0) == 0)
    name = name.substr(5);
  for (const auto &b : buttonNames)
    if (name == b.name)
    {
      bits = b.bits;
      return true;
    }
  return false;
}

static bool StickValue(const std::string &s, int8 &v)
{
  char *end = nullptr;
  const long n = strtol(s.c_str(), &end, 10);
  if (s.empty() || *end || n < -128 || n > 127)
    return false;
  v = (int8)n;
  return true;
}

bool LoadInputScript(const std::string &file, std::vector<ScriptEvent> &events)
{
  FILE *f = fopen(file.c_str(), "r");
  if (!f)
  {
    fprintf(stderr, "cannot open script %s\n", file.c_str());
    return false;
  }
  char line[512];
  int lineNo = 0;
  bool ok = true;
  while (ok && fgets(line, sizeof(line), f))
  {
    lineNo++;
    if (char *hash = strchr(line, '#'))
      *hash = '\0';
    std::vector<std::string> tok;
    for (char *t = strtok(line, " \t\r\n"); t; t = strtok(nullptr, " \t\r\n"))
      tok.push_back(t);
    if (tok.empty())
      continue;
    auto fail = [&](const char *why) { fprintf(stderr, "%s:%d: %s\n", file.c_str(), lineNo, why); ok = false; };
    char *end = nullptr;
    const uint64 frame = strtoull(tok[0].c_str(), &end, 10);
    if (*end || tok.size() < 2) { fail("expected <frame> <command>"); break; }
    const std::string &cmd = tok[1];
    if (cmd == "hold" || cmd == "release" || cmd == "press")
    {
      uint16 bits = 0;
      size_t last = tok.size();
      uint64 pressFrames = 2;
      if (cmd == "press" && tok.size() == 4 && isdigit((unsigned char)tok[3][0]))
      {
        pressFrames = strtoull(tok[3].c_str(), nullptr, 10);
        last = 3;
      }
      for (size_t i = 2; i < last; i++)
      {
        uint16 b;
        if (cmd == "release" && tok[i] == "all")
          bits = 0xFFFF;
        else if (ButtonFromName(tok[i], b))
          bits |= b;
        else { fail(("unknown button " + tok[i]).c_str()); break; }
      }
      if (!ok) break;
      if (cmd == "release")
        events.push_back({ScriptEvent::RELEASE, frame, bits, 0, 0, ""});
      else
        events.push_back({ScriptEvent::HOLD, frame, bits, 0, 0, ""});
      if (cmd == "press")
        events.push_back({ScriptEvent::RELEASE, frame + pressFrames, bits, 0, 0, ""});
    }
    else if (cmd == "stick")
    {
      int8 x, y;
      if (tok.size() != 4 || !StickValue(tok[2], x) || !StickValue(tok[3], y))
        fail("expected stick <x> <y>, each -128..127");
      else
        events.push_back({ScriptEvent::STICK, frame, 0, x, y, ""});
    }
    else if (cmd == "remote")
    {
      const int key = (tok.size() == 3) ? RemoteKeyNumber(tok[2].c_str()) : -1;
      if (key < 0)
        fail("expected remote <key>, a key of the DVD player's remote");
      else
        events.push_back({ScriptEvent::REMOTE, frame, (uint16)key, 0, 0, ""});
    }
    else if (cmd == "shot" && tok.size() == 3)
      events.push_back({ScriptEvent::SHOT, frame, 0, 0, 0, tok[2]});
    else if (cmd == "end")
      events.push_back({ScriptEvent::END, frame, 0, 0, 0, ""});
    else
      fail(("unknown command " + cmd).c_str());
  }
  fclose(f);
  std::stable_sort(events.begin(), events.end(), [](const ScriptEvent &a, const ScriptEvent &b) { return a.frame < b.frame; });
  return ok;
}

void ScriptPlayer::Apply(ControllerData &c) const
{
  c.buttons = SwapBytes(held);
  c.d1.xAxis = x;
  c.d2.yAxis = y;
}

bool ScriptRecorder::Open(const std::string &file, const std::string &game)
{
  f = fopen(file.c_str(), "w");
  if (!f)
    return false;
  fprintf(f, "# recorded by nuance%s%s: <frame> = 1/60 s of emulated time since the game was loaded\n",
    game.empty() ? "" : " from ", game.c_str());
  fflush(f);
  held = 0;
  x = y = 0;
  return true;
}

void ScriptRecorder::Close()
{
  if (f)
    fclose(f);
  f = nullptr;
}

void ScriptRecorder::Frame(const uint64 frame, const uint16 buttons, const int8 nx, const int8 ny)
{
  if (!f || (buttons == held && nx == x && ny == y))
    return;
  for (const char *cmd : {"release", "hold"})
  {
    const uint16 changed = (cmd[0] == 'h') ? (buttons & ~held) : (held & ~buttons);
    if (!changed)
      continue;
    fprintf(f, "%llu %s", (unsigned long long)frame, cmd);
    for (const auto &n : buttonNames)
      if (changed & n.bits)
        fprintf(f, " %s", n.name);
    fprintf(f, "\n");
  }
  if (nx != x || ny != y)
    fprintf(f, "%llu stick %d %d\n", (unsigned long long)frame, nx, ny);
  fflush(f);
  held = buttons;
  x = nx;
  y = ny;
}

void ScriptRecorder::Shot(const uint64 frame, const std::string &name)
{
  if (!f)
    return;
  fprintf(f, "%llu shot %s\n", (unsigned long long)frame, name.c_str());
  fflush(f);
}

void ScriptRecorder::Remote(const uint64 frame, const uint8 key)
{
  const char *name = RemoteKeyName(key);
  if (!f || !name)
    return;
  fprintf(f, "%llu remote %s\n", (unsigned long long)frame, name);
  fflush(f);
}

void ScriptRecorder::Comment(const std::string &text)
{
  if (!f)
    return;
  fprintf(f, "# %s\n", text.c_str());
  fflush(f);
}
