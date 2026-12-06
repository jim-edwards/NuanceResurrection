// InputManager implementation for Linux - keyboard, and a gamepad through the kernel's joystick
// interface (/dev/input/js*, no SDL2 dependency)
#ifndef _WIN32

#include "InputManager.h"
#include "joystick.h"
#include "NuonEnvironment.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/joystick.h>

extern NuonEnvironment nuonEnv;

// Last analog stick position of the gamepad (see InputManager.h)
volatile int8 g_joyAnalogX = 0, g_joyAnalogY = 0;

InputManager::~InputManager() {}

// The gamepad: NUANCE_JOYSTICK names its device, otherwise the first /dev/input/js* with at least two
// axes and four buttons (which leaves out mice and other devices that also show up there). nuance.cfg
// maps its buttons (JOYBUT_<n>_0), axes (JOYAXIS_<n>_<0 = minimum, 1 = maximum>) and analog stick
// (ANALOG_X, ANALOG_Y) as for the Windows build; hats are axes here, so JOYPOV mappings do nothing
class LinuxJoystick
{
public:
  static constexpr int MaxAxes = 16, MaxButtons = 32;

  ~LinuxJoystick() { Close(); }

  // Reads what happened since the last call; tries to find a gamepad now and then while there is none
  void Poll()
  {
    if (fd < 0)
    {
      if (retry-- > 0)
        return;
      retry = 120;
      Open();
      if (fd < 0)
        return;
    }
    js_event e;
    ssize_t n;
    while ((n = read(fd, &e, sizeof(e))) == (ssize_t)sizeof(e))
    {
      const unsigned type = e.type & ~JS_EVENT_INIT;
      if (type == JS_EVENT_BUTTON && e.number < MaxButtons)
        buttons[e.number] = e.value != 0;
      else if (type == JS_EVENT_AXIS && e.number < MaxAxes)
        axes[e.number] = e.value;
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR)
    {
      fprintf(stderr, "gamepad %s: %s\n", name, strerror(errno));
      Close();
    }
  }

  // The NUON controller buttons the gamepad holds
  uint16 Buttons() const
  {
    uint16 bits = 0;
    if (fd < 0)
      return 0;
    for (int i = 0; i < MaxButtons; i++)
      if (buttons[i])
        Add(bits, InputManager::JOYBUT, i, 0);
    for (int i = 0; i < MaxAxes; i++)
    {
      const int v = Axis(i);
      if (v <= -64)
        Add(bits, InputManager::JOYAXIS, i, 0);
      else if (v >= 64)
        Add(bits, InputManager::JOYAXIS, i, 1);
    }
    return bits;
  }

  // The analog stick, right and up positive: each axis reads the gamepad axis its mapping names, negated
  // when the mapping says that axis's minimum is the positive end
  bool IsOpen() const { return fd >= 0; }
  const char *Name() const { return name; }

  int8 Analog(const unsigned int a) const
  {
    const ControllerButtonMapping &m = nuonEnv.GetAnalogMapping(a);
    if (fd < 0 || m.idx < 0 || m.idx >= MaxAxes)
      return 0;
    const int v = m.subIdx ? Axis(m.idx) : -Axis(m.idx);
    return (int8)(v < -128 ? -128 : v > 127 ? 127 : v);
  }

private:
  int fd = -1;
  int retry = 0;
  char name[128] = "";
  int16 axes[MaxAxes] = {};
  bool buttons[MaxButtons] = {};

  int Axis(const int i) const { return axes[i] / 256; } // -128..127, as DirectInput's range in InputManager.cpp

  static void Add(uint16 &bits, const InputManager::InputType type, const int idx, const int subIdx)
  {
    const int bitNum = nuonEnv.GetCTRLRBitnumFromMapping(ControllerButtonMapping(type, idx, subIdx));
    if (bitNum >= 0)
      bits |= 1 << bitNum;
  }

  bool Try(const char *path, const bool any)
  {
    const int f = open(path, O_RDONLY | O_NONBLOCK);
    if (f < 0)
      return false;
    unsigned char numAxes = 0, numButtons = 0;
    char n[sizeof(name)] = "";
    ioctl(f, JSIOCGAXES, &numAxes);
    ioctl(f, JSIOCGBUTTONS, &numButtons);
    if (ioctl(f, JSIOCGNAME(sizeof(n)), n) < 0)
      strcpy(n, path);
    if (!any && (numAxes < 2 || numButtons < 4))
    {
      close(f);
      return false;
    }
    fd = f;
    memcpy(name, n, sizeof(name));
    name[sizeof(name) - 1] = 0;
    fprintf(stderr, "gamepad: %s (%s, %u axes, %u buttons)\n", name, path, numAxes, numButtons);
    return true;
  }

  void Open()
  {
    memset(axes, 0, sizeof(axes));
    memset(buttons, 0, sizeof(buttons));
    if (const char *path = getenv("NUANCE_JOYSTICK"))
    {
      Try(path, true);
      return;
    }
    char path[32];
    for (int i = 0; i < 8 && fd < 0; i++)
    {
      snprintf(path, sizeof(path), "/dev/input/js%d", i);
      Try(path, false);
    }
  }

  void Close()
  {
    if (fd >= 0)
      close(fd);
    fd = -1;
    memset(axes, 0, sizeof(axes));
    memset(buttons, 0, sizeof(buttons));
  }
};

class InputManagerImpl : public InputManager
{
private:
  unsigned int whichController;
  uint16 keyButtons;
  LinuxJoystick joystick;

public:
  InputManagerImpl() : InputManager(), whichController(1), keyButtons(0) {}
  ~InputManagerImpl() {}

  bool Init(HWND) override { return true; }
  void Activate() override {}
  bool SetJoystick(size_t) override { return true; }

  void UpdateState(CONTROLLER_CALLBACK applyState, ANYPRESSED_CALLBACK, void*) override {
    joystick.Poll();
    g_joyAnalogX = joystick.Analog(0);
    g_joyAnalogY = joystick.Analog(1);
    if (applyState) applyState(whichController, keyButtons | joystick.Buttons());
  }

  void keyDown(CONTROLLER_CALLBACK applyState, int16 vkey) override {
    const int bitNum = nuonEnv.GetCTRLRBitnumFromMapping(ControllerButtonMapping(KEY, vkey, 0));
    if (bitNum >= 0) keyButtons |= 1 << bitNum;
    if (applyState) applyState(whichController, keyButtons | joystick.Buttons());
  }

  void keyUp(CONTROLLER_CALLBACK applyState, int16 vkey) override {
    const int bitNum = nuonEnv.GetCTRLRBitnumFromMapping(ControllerButtonMapping(KEY, vkey, 0));
    if (bitNum >= 0) keyButtons &= ~(1 << bitNum);
    if (vkey == 'Z') whichController = 1 - whichController;
    if (applyState) applyState(whichController, keyButtons | joystick.Buttons());
  }

  bool GrabJoystick(HWND, size_t) override { return false; }
  void UngrabJoystick() override {}
  // The gamepad, if there is one: GetCTRLRBitnumFromMapping() only uses gamepad mappings while there is
  const Joystick* EnumJoysticks(size_t* pNumJoysticks) override {
    static Joystick j;
    *pNumJoysticks = joystick.IsOpen() ? 1 : 0;
    snprintf(j.tszName, sizeof(j.tszName), "%s", joystick.Name());
    return &j;
  }
};

InputManager* InputManager::Create() { return new InputManagerImpl(); }

bool InputManager::StrToInputType(const char* str, InputType* type)
{
  if (!strcasecmp("KEY", str)) { *type = KEY; return true; }
  if (!strcasecmp("JOYPOV", str)) { *type = JOYPOV; return true; }
  if (!strcasecmp("JOYAXIS", str)) { *type = JOYAXIS; return true; }
  if (!strcasecmp("JOYBUT", str)) { *type = JOYBUT; return true; }
  return false;
}

const char* InputManager::InputTypeToStr(InputType type)
{
  switch (type) {
    case KEY: return "KEY";
    case JOYPOV: return "JOYPOV";
    case JOYAXIS: return "JOYAXIS";
    case JOYBUT: return "JOYBUT";
    default: return "<unknown>";
  }
}

#endif
