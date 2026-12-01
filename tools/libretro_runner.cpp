// nuance-libretro-runner: a headless libretro frontend for automated tests.
//
// Loads a libretro core (the Nuance one, built with BUILD_LIBRETRO=ON), gives
// it an offscreen OpenGL context through EGL, and runs a game for a number of
// frames the way a frontend would: retro_run once per frame, input from a
// script, screenshots from the frame the core hands over, and the core options
// set from the command line or changed mid-run. It exercises what only the
// libretro build has (its own run loop, the emulation thread, core options,
// unload) without a window or a frontend installed.
//
//   nuance-libretro-runner [options] <core.so> <game>
//
// The script format is nuance-cli's, plus one command:
//   <frame> option <key> <value>   change a core option, as a frontend menu would

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "miniz.h"
#include "../src/libretro.h"

// Core

struct Core
{
  void *handle = nullptr;
  void (*set_environment)(retro_environment_t);
  void (*set_video_refresh)(retro_video_refresh_t);
  void (*set_audio_sample)(retro_audio_sample_t);
  void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
  void (*set_input_poll)(retro_input_poll_t);
  void (*set_input_state)(retro_input_state_t);
  void (*init)(void);
  void (*deinit)(void);
  void (*get_system_info)(retro_system_info *);
  void (*get_system_av_info)(retro_system_av_info *);
  bool (*load_game)(const retro_game_info *);
  void (*unload_game)(void);
  void (*run)(void);
};

static bool LoadCore(const char *path, Core &core)
{
  core.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!core.handle)
  {
    fprintf(stderr, "cannot load %s: %s\n", path, dlerror());
    return false;
  }
  bool ok = true;
  auto sym = [&](const char *name) {
    void *p = dlsym(core.handle, name);
    if (!p) { fprintf(stderr, "core has no %s\n", name); ok = false; }
    return p;
  };
#define SYM(field, name) core.field = reinterpret_cast<decltype(core.field)>(sym(name))
  SYM(set_environment, "retro_set_environment");
  SYM(set_video_refresh, "retro_set_video_refresh");
  SYM(set_audio_sample, "retro_set_audio_sample");
  SYM(set_audio_sample_batch, "retro_set_audio_sample_batch");
  SYM(set_input_poll, "retro_set_input_poll");
  SYM(set_input_state, "retro_set_input_state");
  SYM(init, "retro_init");
  SYM(deinit, "retro_deinit");
  SYM(get_system_info, "retro_get_system_info");
  SYM(get_system_av_info, "retro_get_system_av_info");
  SYM(load_game, "retro_load_game");
  SYM(unload_game, "retro_unload_game");
  SYM(run, "retro_run");
#undef SYM
  return ok;
}

// Options and state shared with the callbacks

struct Options
{
  std::string core, game, script, out = ".", biosDir, report, wav;
  uint64_t frames = 1800, shotEvery = 0;
  double timeout = 0;
  bool thread = false;
  bool fast = false;
  std::vector<std::pair<std::string, std::string>> coreOptions;
};

struct CoreOption
{
  std::string value;
  std::vector<std::string> values;
};

static std::string systemDir, saveDir;
static std::map<std::string, CoreOption> coreOptions;
static std::map<std::string, std::string> requestedOptions; // from --option, before the core has declared any
static bool optionsChanged = false;
static retro_hw_render_callback hwRender = {};
static bool hwRenderRequested = false;
static unsigned logWarnings = 0, logErrors = 0;
static uint16_t heldButtons = 0; // bit n: RETRO_DEVICE_ID_JOYPAD n
static uint64_t audioFrames = 0;
static FILE *wavFile = nullptr;
static bool gotFrame = false;
static unsigned frameWidth = 0, frameHeight = 0;
static std::vector<uint8_t> softwareFrame; // RGB, top-down, when the core does not render with GL

static void LogCallback(enum retro_log_level level, const char *fmt, ...)
{
  static const char *const names[] = {"debug", "info", "warn", "error"};
  if (level == RETRO_LOG_WARN) logWarnings++;
  if (level == RETRO_LOG_ERROR) logErrors++;
  fprintf(stderr, "[core %s] ", level <= RETRO_LOG_ERROR ? names[level] : "?");
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}

// "Description; first|second|third", the first being the default
static void DeclareOption(const retro_variable &v)
{
  CoreOption opt;
  const char *list = strchr(v.value, ';');
  if (list)
  {
    list++;
    while (*list == ' ') list++;
    std::string s = list;
    for (size_t start = 0;;)
    {
      const size_t bar = s.find('|', start);
      opt.values.push_back(s.substr(start, bar - start));
      if (bar == std::string::npos) break;
      start = bar + 1;
    }
  }
  if (!opt.values.empty())
    opt.value = opt.values[0];
  coreOptions[v.key] = opt;
}

static bool SetOption(const std::string &key, const std::string &value)
{
  auto it = coreOptions.find(key);
  if (it == coreOptions.end())
  {
    fprintf(stderr, "the core has no option %s\n", key.c_str());
    return false;
  }
  if (std::find(it->second.values.begin(), it->second.values.end(), value) == it->second.values.end())
  {
    fprintf(stderr, "%s cannot be '%s'; it takes:", key.c_str(), value.c_str());
    for (const auto &v : it->second.values) fprintf(stderr, " '%s'", v.c_str());
    fprintf(stderr, "\n");
    return false;
  }
  if (it->second.value != value)
  {
    it->second.value = value;
    optionsChanged = true;
  }
  return true;
}

static uintptr_t GetCurrentFramebuffer();
static void *GetProcAddress(const char *sym)
{
  return reinterpret_cast<void *>(eglGetProcAddress(sym));
}

static bool Environment(unsigned cmd, void *data)
{
  switch (cmd)
  {
  case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    *static_cast<const char **>(data) = systemDir.c_str();
    return true;
  case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
    *static_cast<const char **>(data) = saveDir.c_str();
    return true;
  case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
    static_cast<retro_log_callback *>(data)->log = LogCallback;
    return true;
  case RETRO_ENVIRONMENT_GET_CAN_DUPE:
    *static_cast<bool *>(data) = true;
    return true;
  case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
    return *static_cast<const retro_pixel_format *>(data) == RETRO_PIXEL_FORMAT_XRGB8888;
  case RETRO_ENVIRONMENT_SET_HW_RENDER:
  {
    retro_hw_render_callback *cb = static_cast<retro_hw_render_callback *>(data);
    if (cb->context_type != RETRO_HW_CONTEXT_OPENGL && cb->context_type != RETRO_HW_CONTEXT_OPENGL_CORE &&
        cb->context_type != RETRO_HW_CONTEXT_OPENGLES3)
      return false;
    cb->get_current_framebuffer = GetCurrentFramebuffer;
    cb->get_proc_address = GetProcAddress;
    hwRender = *cb;
    hwRenderRequested = true;
    return true;
  }
  case RETRO_ENVIRONMENT_SET_VARIABLES:
    for (const retro_variable *v = static_cast<const retro_variable *>(data); v->key; v++)
      DeclareOption(*v);
    for (const auto &r : requestedOptions)
      if (!SetOption(r.first, r.second))
        exit(6);
    optionsChanged = false; // what the core reads first is not a change
    return true;
  case RETRO_ENVIRONMENT_GET_VARIABLE:
  {
    retro_variable *v = static_cast<retro_variable *>(data);
    auto it = coreOptions.find(v->key);
    if (it == coreOptions.end())
      return false;
    v->value = it->second.value.c_str();
    return true;
  }
  case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
    *static_cast<bool *>(data) = optionsChanged;
    optionsChanged = false;
    return true;
  case RETRO_ENVIRONMENT_SET_MESSAGE:
    fprintf(stderr, "[core message] %s\n", static_cast<const retro_message *>(data)->msg);
    return true;
  case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
  case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
    return true;
  default:
    return false;
  }
}

static void InputPoll(void) {}

static int16_t InputState(unsigned port, unsigned device, unsigned index, unsigned id)
{
  (void)index;
  if (port != 0)
    return 0;
  if (device == RETRO_DEVICE_JOYPAD)
  {
    return id < 16 && (heldButtons >> id) & 1;
  }
  return 0; // analog stick and mouse at rest
}

static void AudioSample(int16_t left, int16_t right)
{
  const int16_t frame[2] = {left, right};
  audioFrames++;
  if (wavFile) fwrite(frame, sizeof(frame), 1, wavFile);
}

static size_t AudioSampleBatch(const int16_t *data, size_t frames)
{
  audioFrames += frames;
  if (wavFile) fwrite(data, 4, frames, wavFile);
  return frames;
}

static void VideoRefresh(const void *data, unsigned width, unsigned height, size_t pitch)
{
  if (!data)
    return; // a repeat of the previous frame
  gotFrame = true;
  frameWidth = width;
  frameHeight = height;
  if (data == RETRO_HW_FRAME_BUFFER_VALID)
    return; // it is in the framebuffer object, read when a screenshot is wanted
  softwareFrame.resize(width * height * 3);
  for (unsigned y = 0; y < height; y++)
  {
    const uint32_t *src = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(data) + y * pitch);
    uint8_t *dst = &softwareFrame[y * width * 3];
    for (unsigned x = 0; x < width; x++, dst += 3)
    {
      dst[0] = src[x] >> 16;
      dst[1] = src[x] >> 8;
      dst[2] = src[x];
    }
  }
}

// Offscreen GL: an EGL context without any window, drawing into a framebuffer object.
// The GL calls go through pointers from eglGetProcAddress: the core brings its own
// loader, and this one stays out of its way.

static EGLDisplay eglDisplay = EGL_NO_DISPLAY;
static EGLContext eglContext = EGL_NO_CONTEXT;
static GLuint fbo = 0, colorBuffer = 0;
static unsigned fboWidth = 0, fboHeight = 0;

static PFNGLGENFRAMEBUFFERSPROC pglGenFramebuffers;
static PFNGLBINDFRAMEBUFFERPROC pglBindFramebuffer;
static PFNGLGENRENDERBUFFERSPROC pglGenRenderbuffers;
static PFNGLBINDRENDERBUFFERPROC pglBindRenderbuffer;
static PFNGLRENDERBUFFERSTORAGEPROC pglRenderbufferStorage;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC pglFramebufferRenderbuffer;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC pglCheckFramebufferStatus;
static void (APIENTRY *pglReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static void (APIENTRY *pglPixelStorei)(GLenum, GLint);
static const GLubyte *(APIENTRY *pglGetString)(GLenum);

static uintptr_t GetCurrentFramebuffer() { return fbo; }

static EGLDisplay OpenEGLDisplay()
{
  // A GPU without a window system first (NVIDIA: device platform, Mesa: surfaceless), then whatever the default is
  auto getPlatformDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
  auto queryDevices = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
  if (getPlatformDisplay && queryDevices)
  {
    EGLDeviceEXT devices[8];
    EGLint numDevices = 0;
    if (queryDevices(8, devices, &numDevices))
      for (EGLint i = 0; i < numDevices; i++)
      {
        EGLDisplay d = getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
        if (d != EGL_NO_DISPLAY && eglInitialize(d, nullptr, nullptr))
          return d;
      }
  }
  if (getPlatformDisplay)
  {
    EGLDisplay d = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (d != EGL_NO_DISPLAY && eglInitialize(d, nullptr, nullptr))
      return d;
  }
  EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (d != EGL_NO_DISPLAY && eglInitialize(d, nullptr, nullptr))
    return d;
  return EGL_NO_DISPLAY;
}

static bool InitOffscreenGL(unsigned width, unsigned height)
{
  const bool gles = hwRender.context_type == RETRO_HW_CONTEXT_OPENGLES3;
  eglDisplay = OpenEGLDisplay();
  if (eglDisplay == EGL_NO_DISPLAY)
  {
    fprintf(stderr, "EGL: no display\n");
    return false;
  }
  if (!eglBindAPI(gles ? EGL_OPENGL_ES_API : EGL_OPENGL_API))
  {
    fprintf(stderr, "EGL: no %s\n", gles ? "OpenGL ES" : "desktop OpenGL");
    return false;
  }
  // The default surface type is a window, which a display without a window system has no config for
  const EGLint configAttribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                   EGL_RENDERABLE_TYPE, gles ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT, EGL_NONE };
  EGLConfig config;
  EGLint numConfigs = 0;
  if (!eglChooseConfig(eglDisplay, configAttribs, &config, 1, &numConfigs) || numConfigs == 0)
  {
    fprintf(stderr, "EGL: no config\n");
    return false;
  }
  std::vector<EGLint> contextAttribs;
  if (gles || hwRender.context_type == RETRO_HW_CONTEXT_OPENGL_CORE)
  {
    contextAttribs = { EGL_CONTEXT_MAJOR_VERSION, (EGLint)std::max(hwRender.version_major, gles ? 3u : 1u),
                       EGL_CONTEXT_MINOR_VERSION, (EGLint)hwRender.version_minor };
    if (!gles)
      contextAttribs.insert(contextAttribs.end(), { EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT });
  }
  contextAttribs.push_back(EGL_NONE);
  eglContext = eglCreateContext(eglDisplay, config, EGL_NO_CONTEXT, contextAttribs.data());
  if (eglContext == EGL_NO_CONTEXT || !eglMakeCurrent(eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, eglContext))
  {
    fprintf(stderr, "EGL: cannot make a surfaceless context current (0x%04X)\n", eglGetError());
    return false;
  }

#define GL(name) (p##name = reinterpret_cast<decltype(p##name)>(eglGetProcAddress(#name)))
  if (!GL(glGenFramebuffers) || !GL(glBindFramebuffer) || !GL(glGenRenderbuffers) || !GL(glBindRenderbuffer) ||
      !GL(glRenderbufferStorage) || !GL(glFramebufferRenderbuffer) || !GL(glCheckFramebufferStatus) ||
      !GL(glReadPixels) || !GL(glPixelStorei) || !GL(glGetString))
  {
    fprintf(stderr, "GL: framebuffer objects missing\n");
    return false;
  }
#undef GL

  fboWidth = width;
  fboHeight = height;
  pglGenFramebuffers(1, &fbo);
  pglGenRenderbuffers(1, &colorBuffer);
  pglBindRenderbuffer(GL_RENDERBUFFER, colorBuffer);
  pglRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
  pglBindFramebuffer(GL_FRAMEBUFFER, fbo);
  pglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colorBuffer);
  if (pglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
  {
    fprintf(stderr, "GL: offscreen framebuffer incomplete\n");
    return false;
  }
  fprintf(stderr, "GL: %s on %s (offscreen)\n", (const char *)pglGetString(GL_VERSION), (const char *)pglGetString(GL_RENDERER));
  return true;
}

static bool SaveScreenshot(const std::string &file)
{
  if (!gotFrame)
    return false;
  std::vector<uint8_t> pixels;
  unsigned width = frameWidth, height = frameHeight;
  bool bottomUp = false;
  if (fbo && softwareFrame.empty())
  {
    width = std::min(width, fboWidth);
    height = std::min(height, fboHeight);
    pixels.resize(width * height * 3);
    pglBindFramebuffer(GL_FRAMEBUFFER, fbo);
    pglPixelStorei(GL_PACK_ALIGNMENT, 1);
    pglReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    bottomUp = hwRender.bottom_left_origin;
  }
  else
    pixels = softwareFrame;

  size_t len = 0;
  void *png = tdefl_write_image_to_png_file_in_memory_ex(pixels.data(), width, height, 3, &len, MZ_DEFAULT_LEVEL, bottomUp);
  if (!png)
    return false;
  FILE *f = fopen(file.c_str(), "wb");
  const bool ok = f && fwrite(png, 1, len, f) == len;
  if (f)
    fclose(f);
  mz_free(png);
  return ok;
}

// Script

struct ScriptEvent
{
  enum Kind { HOLD, RELEASE, SHOT, OPTION, END } kind;
  uint64_t frame;
  uint16_t buttons;
  std::string a, b;
};

// The names nuance-cli's scripts use, as the core maps them from a libretro joypad
static const struct { const char *name; unsigned id; } buttonNames[] = {
  {"UP", RETRO_DEVICE_ID_JOYPAD_UP}, {"DOWN", RETRO_DEVICE_ID_JOYPAD_DOWN},
  {"LEFT", RETRO_DEVICE_ID_JOYPAD_LEFT}, {"RIGHT", RETRO_DEVICE_ID_JOYPAD_RIGHT},
  {"A", RETRO_DEVICE_ID_JOYPAD_A}, {"B", RETRO_DEVICE_ID_JOYPAD_B},
  {"START", RETRO_DEVICE_ID_JOYPAD_START}, {"NUON", RETRO_DEVICE_ID_JOYPAD_SELECT},
  {"L", RETRO_DEVICE_ID_JOYPAD_L}, {"R", RETRO_DEVICE_ID_JOYPAD_R},
  {"C_UP", RETRO_DEVICE_ID_JOYPAD_X}, {"C_LEFT", RETRO_DEVICE_ID_JOYPAD_Y},
  {"C_DOWN", RETRO_DEVICE_ID_JOYPAD_L2}, {"C_RIGHT", RETRO_DEVICE_ID_JOYPAD_R2},
};

static bool ButtonFromName(std::string name, uint16_t &bits)
{
  std::transform(name.begin(), name.end(), name.begin(), ::toupper);
  if (name.rfind("DPAD_", 0) == 0)
    name = name.substr(5);
  for (const auto &b : buttonNames)
    if (name == b.name)
    {
      bits = 1u << b.id;
      return true;
    }
  return false;
}

static bool LoadScript(const std::string &file, std::vector<ScriptEvent> &events)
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
    auto fail = [&](const std::string &why) { fprintf(stderr, "%s:%d: %s\n", file.c_str(), lineNo, why.c_str()); ok = false; };
    char *end = nullptr;
    const uint64_t frame = strtoull(tok[0].c_str(), &end, 10);
    if (*end || tok.size() < 2) { fail("expected <frame> <command>"); break; }
    const std::string &cmd = tok[1];
    if (cmd == "hold" || cmd == "release" || cmd == "press")
    {
      uint16_t bits = 0;
      size_t last = tok.size();
      uint64_t pressFrames = 2;
      if (cmd == "press" && tok.size() == 4 && isdigit((unsigned char)tok[3][0]))
      {
        pressFrames = strtoull(tok[3].c_str(), nullptr, 10);
        last = 3;
      }
      for (size_t i = 2; i < last; i++)
      {
        uint16_t b;
        if (cmd == "release" && tok[i] == "all")
          bits = 0xFFFF;
        else if (ButtonFromName(tok[i], b))
          bits |= b;
        else { fail("unknown button " + tok[i]); break; }
      }
      if (!ok) break;
      events.push_back({cmd == "release" ? ScriptEvent::RELEASE : ScriptEvent::HOLD, frame, bits, "", ""});
      if (cmd == "press")
        events.push_back({ScriptEvent::RELEASE, frame + pressFrames, bits, "", ""});
    }
    else if (cmd == "shot" && tok.size() == 3)
      events.push_back({ScriptEvent::SHOT, frame, 0, tok[2], ""});
    else if (cmd == "option" && tok.size() == 4)
      events.push_back({ScriptEvent::OPTION, frame, 0, tok[2], tok[3]});
    else if (cmd == "end")
      events.push_back({ScriptEvent::END, frame, 0, "", ""});
    else
      fail("unknown command " + cmd);
  }
  fclose(f);
  std::stable_sort(events.begin(), events.end(), [](const ScriptEvent &a, const ScriptEvent &b) { return a.frame < b.frame; });
  return ok;
}

// Command line

static void Usage()
{
  fprintf(stderr,
    "usage: nuance-libretro-runner [options] <core.so> <game>\n"
    "  --frames N          run this many frames (retro_run calls), default 1800\n"
    "  --script FILE       frame-stamped input, screenshot and option script\n"
    "  --shot-every N      also save a screenshot every N frames\n"
    "  --out DIR           where screenshots go, default .\n"
    "  --bios-dir DIR      where bios.cof, minibios.cof and minibiosX.cof are,\n"
    "                      default the core's directory\n"
    "  --option KEY=VALUE  set a core option (repeatable)\n"
    "  --thread            run the emulation on its own thread (NUANCE_EMU_THREAD=1)\n"
    "  --fast              call retro_run as fast as the core returns, not at the\n"
    "                      core's frame rate (the core's clock is the host's, so a\n"
    "                      frontend's pacing changes what it does)\n"
    "  --wav FILE          save the audio the core produces\n"
    "  --report FILE       write the JSON report there instead of stdout\n"
    "  --timeout SECONDS   give up after this much host time\n"
    "exit codes: 0 ran all frames, 2 load failed, 5 timeout, 6 bad script or option, 7 no picture\n");
}

static bool ParseArgs(int argc, char **argv, Options &opt)
{
  for (int i = 1; i < argc; i++)
  {
    const std::string a = argv[i];
    auto next = [&](const char *what) -> const char * {
      if (i + 1 >= argc) { fprintf(stderr, "%s needs %s\n", a.c_str(), what); return nullptr; }
      return argv[++i];
    };
    const char *v;
    if (a == "--frames") { if (!(v = next("a number"))) return false; opt.frames = strtoull(v, nullptr, 10); }
    else if (a == "--script") { if (!(v = next("a file"))) return false; opt.script = v; }
    else if (a == "--shot-every") { if (!(v = next("a number"))) return false; opt.shotEvery = strtoull(v, nullptr, 10); }
    else if (a == "--out") { if (!(v = next("a directory"))) return false; opt.out = v; }
    else if (a == "--bios-dir") { if (!(v = next("a directory"))) return false; opt.biosDir = v; }
    else if (a == "--report") { if (!(v = next("a file"))) return false; opt.report = v; }
    else if (a == "--wav") { if (!(v = next("a file"))) return false; opt.wav = v; }
    else if (a == "--timeout") { if (!(v = next("seconds"))) return false; opt.timeout = atof(v); }
    else if (a == "--thread") opt.thread = true;
    else if (a == "--fast") opt.fast = true;
    else if (a == "--option")
    {
      if (!(v = next("KEY=VALUE"))) return false;
      const char *eq = strchr(v, '=');
      if (!eq) { fprintf(stderr, "--option needs KEY=VALUE\n"); return false; }
      opt.coreOptions.push_back({std::string(v, eq - v), eq + 1});
    }
    else if (a == "-h" || a == "--help") return false;
    else if (!a.empty() && a[0] == '-') { fprintf(stderr, "unknown option %s\n", a.c_str()); return false; }
    else if (opt.core.empty()) opt.core = a;
    else if (opt.game.empty()) opt.game = a;
    else { fprintf(stderr, "only one core and one game, please\n"); return false; }
  }
  return !opt.core.empty() && !opt.game.empty();
}

static std::string JsonString(const std::string &s)
{
  std::string r = "\"";
  for (char c : s)
  {
    if (c == '"' || c == '\\') { r += '\\'; r += c; }
    else if ((unsigned char)c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); r += buf; }
    else r += c;
  }
  return r + "\"";
}

// Without resolving links: a disc image linked as .iso has to keep that name
static std::string Absolute(const std::string &path)
{
  if (!path.empty() && path[0] == '/')
    return path;
  char cwd[4096];
  return getcwd(cwd, sizeof(cwd)) ? std::string(cwd) + "/" + path : path;
}

static void WriteWavHeader(FILE *f, uint32_t sampleRate, uint64_t frames)
{
  const uint32_t dataBytes = (uint32_t)std::min<uint64_t>(frames * 4, 0xFFFFFFF0u);
  auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
  auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
  fseek(f, 0, SEEK_SET);
  fwrite("RIFF", 4, 1, f); u32(36 + dataBytes); fwrite("WAVEfmt ", 8, 1, f);
  u32(16); u16(1); u16(2); u32(sampleRate); u32(sampleRate * 4); u16(4); u16(16);
  fwrite("data", 4, 1, f); u32(dataBytes);
}

int main(int argc, char **argv)
{
  Options opt;
  if (!ParseArgs(argc, argv, opt))
  {
    Usage();
    return 6;
  }
  std::vector<ScriptEvent> events;
  if (!opt.script.empty() && !LoadScript(opt.script, events))
    return 6;
  for (const auto &o : opt.coreOptions)
    requestedOptions[o.first] = o.second;

  if (opt.timeout > 0)
  {
    // retro_run never coming back is a result too
    const double timeout = opt.timeout;
    std::thread([timeout]() {
      std::this_thread::sleep_for(std::chrono::duration<double>(timeout));
      fprintf(stderr, "timeout after %.0f s\n", timeout);
      fflush(stderr);
      _exit(5);
    }).detach();
  }

  if (opt.thread)
    setenv("NUANCE_EMU_THREAD", "1", 1);

  // The core looks for its BIOS files in <system>/nuance/: one made under the output directory
  // links to them, so a build directory works as it is
  mkdir(opt.out.c_str(), 0755);
  const std::string out = Absolute(opt.out);
  const std::string biosDir = Absolute(opt.biosDir.empty() ? opt.core.substr(0, opt.core.find_last_of('/') + 1) + "." : opt.biosDir);
  systemDir = out + "/system";
  saveDir = out + "/saves";
  mkdir(systemDir.c_str(), 0755);
  mkdir((systemDir + "/nuance").c_str(), 0755);
  mkdir(saveDir.c_str(), 0755);
  for (const char *f : {"bios.cof", "minibios.cof", "minibiosX.cof", "nuance.cfg"})
  {
    const std::string link = systemDir + "/nuance/" + f;
    unlink(link.c_str());
    if (symlink((biosDir + "/" + f).c_str(), link.c_str()) != 0)
      perror(link.c_str());
  }

  Core core;
  if (!LoadCore(opt.core.c_str(), core))
    return 2;
  core.set_environment(Environment);
  core.set_video_refresh(VideoRefresh);
  core.set_audio_sample(AudioSample);
  core.set_audio_sample_batch(AudioSampleBatch);
  core.set_input_poll(InputPoll);
  core.set_input_state(InputState);
  core.init();

  retro_system_info sysInfo = {};
  core.get_system_info(&sysInfo);

  const std::string game = Absolute(opt.game);
  retro_game_info gameInfo = {};
  gameInfo.path = game.c_str();
  std::vector<uint8_t> gameData;
  if (!sysInfo.need_fullpath)
  {
    if (FILE *f = fopen(game.c_str(), "rb"))
    {
      fseek(f, 0, SEEK_END);
      gameData.resize(ftell(f));
      fseek(f, 0, SEEK_SET);
      gameData.resize(fread(gameData.data(), 1, gameData.size(), f));
      fclose(f);
    }
    gameInfo.data = gameData.data();
    gameInfo.size = gameData.size();
  }
  const auto loadStart = std::chrono::steady_clock::now();
  if (!core.load_game(&gameInfo))
  {
    fprintf(stderr, "retro_load_game failed for %s\n", game.c_str());
    return 2;
  }
  retro_system_av_info av = {};
  core.get_system_av_info(&av);
  if (hwRenderRequested)
  {
    if (!InitOffscreenGL(av.geometry.max_width, av.geometry.max_height))
      return 2;
    if (hwRender.context_reset)
      hwRender.context_reset();
  }
  if (!opt.wav.empty() && (wavFile = fopen(opt.wav.c_str(), "wb")))
    WriteWavHeader(wavFile, (uint32_t)av.timing.sample_rate, 0);

  struct Shot { uint64_t frame; std::string file; bool ok; };
  std::vector<Shot> shots;
  auto shot = [&](uint64_t frame, const std::string &name) {
    const std::string file = out + "/" + name + ".png";
    shots.push_back({frame, file, SaveScreenshot(file)});
  };

  const auto runStart = std::chrono::steady_clock::now();
  uint64_t frame = 0;
  size_t nextEvent = 0;
  bool scriptEnd = false, badOption = false;
  while (frame < opt.frames && !scriptEnd)
  {
    core.run();
    frame++;
    if (!opt.fast && av.timing.fps > 0)
      std::this_thread::sleep_until(runStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(frame / av.timing.fps))); // as a frontend waiting for the display would
    for (; nextEvent < events.size() && events[nextEvent].frame <= frame; nextEvent++)
    {
      const ScriptEvent &e = events[nextEvent];
      switch (e.kind)
      {
      case ScriptEvent::HOLD: heldButtons |= e.buttons; break;
      case ScriptEvent::RELEASE: heldButtons &= ~e.buttons; break;
      case ScriptEvent::SHOT: shot(frame, e.a); break;
      case ScriptEvent::OPTION: if (!SetOption(e.a, e.b)) badOption = scriptEnd = true; break;
      case ScriptEvent::END: scriptEnd = true; break;
      }
    }
    if (opt.shotEvery && (frame % opt.shotEvery) == 0)
    {
      char name[32];
      snprintf(name, sizeof(name), "frame_%06llu", (unsigned long long)frame);
      shot(frame, name);
    }
  }
  const auto runEnd = std::chrono::steady_clock::now();
  const double runSeconds = std::chrono::duration<double>(runEnd - runStart).count();
  const double loadSeconds = std::chrono::duration<double>(runStart - loadStart).count();

  // A frontend unloads the game and the core before it quits, so the run does too
  core.unload_game();
  core.deinit();
  if (wavFile)
  {
    WriteWavHeader(wavFile, (uint32_t)av.timing.sample_rate, audioFrames);
    fclose(wavFile);
  }

  int result = 0;
  const char *resultName = "done";
  if (badOption) { result = 6; resultName = "bad_option"; }
  else if (!gotFrame) { result = 7; resultName = "no_picture"; }

  char numbers[512];
  snprintf(numbers, sizeof(numbers),
    "  \"frames\": %llu,\n"
    "  \"load_seconds\": %.3f,\n"
    "  \"run_seconds\": %.3f,\n"
    "  \"host_fps\": %.1f,\n"
    "  \"av\": {\"width\": %u, \"height\": %u, \"fps\": %.3f, \"sample_rate\": %.0f},\n"
    "  \"audio_frames\": %llu,\n"
    "  \"audio_frames_per_video_frame\": %.1f,\n"
    "  \"audio_rate\": %.0f,\n"
    "  \"log_warnings\": %u,\n"
    "  \"log_errors\": %u,\n",
    (unsigned long long)frame, loadSeconds, runSeconds, runSeconds > 0 ? frame / runSeconds : 0.0,
    av.geometry.base_width, av.geometry.base_height, av.timing.fps, av.timing.sample_rate,
    (unsigned long long)audioFrames, frame ? (double)audioFrames / frame : 0.0, runSeconds > 0 ? audioFrames / runSeconds : 0.0, logWarnings, logErrors);
  std::string report = "{\n";
  report += "  \"core\": " + JsonString(sysInfo.library_name ? std::string(sysInfo.library_name) + " " + (sysInfo.library_version ? sysInfo.library_version : "") : "") + ",\n";
  report += "  \"game\": " + JsonString(game) + ",\n";
  report += "  \"result\": " + JsonString(resultName) + ",\n";
  report += "  \"threaded\": " + std::string(opt.thread ? "true" : "false") + ",\n";
  report += "  \"paced\": " + std::string(opt.fast ? "false" : "true") + ",\n";
  report += "  \"hw_render\": " + std::string(hwRenderRequested ? "true" : "false") + ",\n";
  report += numbers;
  report += "  \"options\": {";
  bool first = true;
  for (const auto &o : coreOptions)
  {
    report += std::string(first ? "" : ", ") + JsonString(o.first) + ": " + JsonString(o.second.value);
    first = false;
  }
  report += "},\n  \"shots\": [";
  for (size_t i = 0; i < shots.size(); i++)
    report += std::string(i ? ", " : "") + "{\"frame\": " + std::to_string(shots[i].frame) + ", \"file\": " + JsonString(shots[i].file) + ", \"ok\": " + (shots[i].ok ? "true" : "false") + "}";
  report += "]\n}\n";

  if (opt.report.empty())
    fputs(report.c_str(), stdout);
  else if (FILE *f = fopen(opt.report.c_str(), "w"))
  {
    fputs(report.c_str(), f);
    fclose(f);
  }

  // The core's static destructors are not part of what is tested here
  fflush(stdout);
  fflush(stderr);
  _exit(result);
}
