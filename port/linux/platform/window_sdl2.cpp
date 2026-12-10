// The window layer (platform.h) on SDL2: the game's window, its events, video modes, the cursor and the mouse, where
// osw.cpp has a Win32 window class, MainWndProc, DirectDraw's mode list and DirectInput's mouse.
//
// Keys are translated as osw.cpp's gtaTranslateKey translates Windows' virtual keys: the named keys to RsKeyCodes, and
// the rest to the character MapVirtualKey gives (an upper-case letter, a digit, the unshifted punctuation). The window
// is made for a GL ES 2.0 context with 24-bit depth and 8-bit stencil, as Android's driver wants (Android's Linux
// port, port/linux/platform/SDL.cpp, asks SDL for the same); it is made with the window, through the first of SDL's GL
// paths that gives a context which draws (StartGL, #4745), the renderer takes it and swaps in PortWindowSwap.
//
// The pads are SDL's game controllers, shaped as the DirectInput pad PC's defaults are written for (a PlayStation 2
// pad on a USB adapter, as ControllerConfig.cpp's UpdateJoyInConfigMenus_ButtonDown names its buttons), and SDL's
// other game devices' joysticks as they come (no keyboard's or mouse's control interface, #4644);
// platform/dinput_port.cpp gives them to osw.cpp's pad code (docs/linux-port.md#input). SDL's hot-plug events become
// PORT_EVENT_PADS_CHANGED.
#include "platform.h"

#include <SDL.h>
#if defined(GTASA_PORT_VULKAN)
#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <SDL_syswm.h>
#endif
#include <SDL_vulkan.h>
#endif
#if defined(__APPLE__)
#include <SDL_metal.h>
#endif
#include <pthread.h>
#include <time.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

#include "skeleton/skeleton.h"

#if defined(__ANDROID__)
extern void PortRendererClose();
extern bool PortRendererResumeWorker();
#endif

namespace {

SDL_Window *window;
// the selection window's display (#4686), and whether the renderer draws with Vulkan (a window made for it)
int chosenDisplay;
bool vulkanWindow;
// the null renderer's build (no GL ES 2, GTASA_PORT_RENDERER_NULL): a window with no GL context, which draws nothing.
// macOS has no GL ES at all, so its null build's window can only be this one (docs/macos-port.md)
#if defined(GTASA_PORT_RENDERER_NULL)
const bool plainWindow = true;
#else
const bool plainWindow = false;
#endif
// macOS's Metal backend (#4680): the window's Metal view and its CAMetalLayer
bool metalWindow;
#if defined(__APPLE__)
SDL_MetalView metalView;
#endif
SDL_GLContext context;
bool windowFullScreen;
int wheelSinceRead;
int gameWidth, gameHeight;  // the video mode's, which the renderer scales to the window

// the event pumps (#4742): the thread SDL's video was initialised on, the only one that may read the window system's
// events, and when they were last read (PortNanoseconds; 0 before the first), for PortWindowKeepAlive and the trace's
// long gaps
pthread_t eventThread;
#if defined(__ANDROID__)
// SDL 2.30.9 backs up EGL on the event thread after delivering background events.
// Drain and stop the worker before that backup. Keep synchronous rendering thereafter.
bool handingOffContext = false;
bool androidBackgroundWait = false;
int SDLCALL AndroidBackgroundWatch(void *, SDL_Event *event)
{
    if (event->type == SDL_APP_WILLENTERBACKGROUND &&
        pthread_equal(pthread_self(), eventThread) && !handingOffContext) {
        handingOffContext = true;
        PortRendererClose();
        handingOffContext = false;
        fprintf(stderr, "android lifecycle: renderer handed back to event thread\n");
        if (!androidBackgroundWait) {
            androidBackgroundWait = true;
            PortHangWaitForUser(true);
        }
    }
    return 1;
}
#endif
unsigned long long lastPump;
bool pumpTrace;
// the trace's longest gap, and the pump that ended it, said at the end
unsigned long long longestGap;
const char *longestGapUntil;

// a gap between two pumps the trace reports: long enough to be more than a slow frame, well short of the compositors'
// timeouts (Hyprland's and GNOME's pings, X11's _NET_WM_PING: a few seconds)
const unsigned long long PUMP_GAP_TRACE_NS = 200000000ull;

void NotePump(const char *where)
{
    unsigned long long now = PortNanoseconds();
    if (pumpTrace && lastPump && now - lastPump >= PUMP_GAP_TRACE_NS)
        fprintf(stderr, "SDL2: no event pump for %.0f ms, until %s\n", (now - lastPump) / 1e6, where);
    if (lastPump && now - lastPump > longestGap) {
        longestGap = now - lastPump;
        longestGapUntil = where;
    }
    lastPump = now;
}

// where the game's screen is in the window (in the window's coordinates, the mouse's): the largest rectangle of the
// mode's aspect, centred, as the renderer blits it (renderer/glue/rwmbr_os.cpp's OS_ScreenSwapBuffers)
bool GameRect(int *x, int *y, int *width, int *height)
{
    int windowWidth, windowHeight;
    if (!window || gameWidth <= 0 || gameHeight <= 0)
        return false;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);
    if (windowWidth <= 0 || windowHeight <= 0 || (windowWidth == gameWidth && windowHeight == gameHeight))
        return false;
    *width = windowWidth;
    *height = windowHeight;
    if ((long long)windowWidth * gameHeight > (long long)windowHeight * gameWidth)
        *width = (int)((long long)windowHeight * gameWidth / gameHeight);
    else
        *height = (int)((long long)windowWidth * gameHeight / gameWidth);
    *x = (windowWidth - *width) / 2;
    *y = (windowHeight - *height) / 2;
    return true;
}

int TranslateKey(const SDL_Keysym &key)
{
    switch (key.sym) {
    case SDLK_ESCAPE: return rsESC;
    case SDLK_F1: return rsF1;
    case SDLK_F2: return rsF2;
    case SDLK_F3: return rsF3;
    case SDLK_F4: return rsF4;
    case SDLK_F5: return rsF5;
    case SDLK_F6: return rsF6;
    case SDLK_F7: return rsF7;
    case SDLK_F8: return rsF8;
    case SDLK_F9: return rsF9;
    case SDLK_F10: return rsF10;
    case SDLK_F11: return rsF11;
    case SDLK_F12: return rsF12;
    case SDLK_INSERT: return rsINS;
    case SDLK_DELETE: return rsDEL;
    case SDLK_HOME: return rsHOME;
    case SDLK_END: return rsEND;
    case SDLK_PAGEUP: return rsPGUP;
    case SDLK_PAGEDOWN: return rsPGDN;
    case SDLK_UP: return rsUP;
    case SDLK_DOWN: return rsDOWN;
    case SDLK_LEFT: return rsLEFT;
    case SDLK_RIGHT: return rsRIGHT;
    case SDLK_KP_DIVIDE: return rsNUMPAD_FRW_SLASH;
    case SDLK_KP_MULTIPLY: return rsNUMPAD_STAR;
    case SDLK_KP_PLUS: return rsNUMPAD_PLUS_SIGN;
    case SDLK_KP_MINUS: return rsNUMPAD_MINUS;
    case SDLK_KP_PERIOD: return rsNUMPAD_DOT;
    case SDLK_KP_1: return rsNUMPAD_ONE;
    case SDLK_KP_2: return rsNUMPAD_TWO;
    case SDLK_KP_3: return rsNUMPAD_THREE;
    case SDLK_KP_4: return rsNUMPAD_FOUR;
    case SDLK_KP_5: return rsNUMPAD_FIVE;
    case SDLK_NUMLOCKCLEAR: return rsNUMLOCK;
    case SDLK_KP_6: return rsNUMPAD_SIX;
    case SDLK_KP_7: return rsNUMPAD_SEVEN;
    case SDLK_KP_8: return rsNUMPAD_EIGHT;
    case SDLK_KP_9: return rsNUMPAD_NINE;
    case SDLK_KP_0: return rsNUMPAD_ZERO;
    case SDLK_KP_ENTER: return rsNUMPAD_ENTER;
    case SDLK_SCROLLLOCK: return rsSCROLL_LOCK;
    case SDLK_PAUSE: return rsPAUSE_BREAK;
    case SDLK_BACKSPACE: return rsBACKSP;
    case SDLK_TAB: return rsTAB;
    case SDLK_CAPSLOCK: return rsCAPSLK;
    case SDLK_RETURN: return rsENTER;
    // the shift keys go through gtaTranslateShiftKey, as on Windows XP and later (osw.cpp's WM_KEYDOWN)
    case SDLK_LSHIFT: case SDLK_RSHIFT: return rsNULL;
    case SDLK_LCTRL: return rsLCTRL;
    case SDLK_RCTRL: return rsRCTRL;
    case SDLK_LALT: return rsLALT;
    case SDLK_RALT: return rsRALT;
    case SDLK_LGUI: return rsLEFT_WINDOW_KEY;
    case SDLK_RGUI: return rsRIGHT_WINDOW_KEY;
    case SDLK_APPLICATION: return rsRIGHT_CLICK_MENU;
    default:
        if (key.sym >= 'a' && key.sym <= 'z')
            return key.sym - 'a' + 'A';
        if (key.sym > 0 && key.sym < 255)
            return key.sym;
        return rsNULL;
    }
}

// ---- $GTASA_PORT_TEST_PAD: a virtual game controller driven from a file, for tests on a virtual display ----
//
// SDL's virtual joystick API (SDL_JoystickAttachVirtualEx) makes a game controller with SDL's button and axis order;
// lines read from the named file or FIFO set it: "axis <n> <-32768..32767>", "button <n> <0|1>"; "detach" unplugs it
// and "attach" plugs it in again (a new device, as a real pad plugged in again is). "attach <type>" plugs in another
// virtual joystick of an SDL joystick type (unknown, gamecontroller, wheel, arcadestick, flightstick, dancepad,
// guitar, drumkit, arcadepad, throttle: SDL_JoystickType's names), with 19 buttons, an axis and a hat, as the keyboard
// interface of #4644 has; $GTASA_PORT_TEST_PAD_EXTRA lists such types (comma-separated) to attach at start. With
// $GTASA_PORT_TEST_PAD set, only virtual pads are enumerated, so a test never opens a real device.
bool testPads;  // $GTASA_PORT_TEST_PAD is set
SDL_Joystick *testPad;
int testPadFile = -1;
std::string testPadLine;

const char *const joystickTypeNames[] = {"unknown",    "gamecontroller", "wheel",   "arcadestick", "flightstick",
                                         "dancepad",   "guitar",         "drumkit", "arcadepad",   "throttle"};

const char *JoystickTypeName(SDL_JoystickType type)
{
    return type >= 0 && type < (int)(sizeof(joystickTypeNames) / sizeof(joystickTypeNames[0]))
               ? joystickTypeNames[type]
               : "?";
}

// the device index of an attached joystick's instance id, or -1
int DeviceIndexOf(SDL_JoystickID id)
{
    int total = SDL_NumJoysticks();
    for (int i = 0; i < total; i++) {
        if (SDL_JoystickGetDeviceInstanceID(i) == id)
            return i;
    }
    return -1;
}

void AttachTestJoystick(const char *typeName)
{
    int type = -1;
    for (int i = 0; i < (int)(sizeof(joystickTypeNames) / sizeof(joystickTypeNames[0])); i++) {
        if (!strcmp(typeName, joystickTypeNames[i]))
            type = i;
    }
    if (type < 0) {
        fprintf(stderr, "test pad: no joystick type %s\n", typeName);
        return;
    }
    SDL_VirtualJoystickDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = (Uint16)type;
    desc.naxes = 1;
    desc.nbuttons = 19;
    desc.nhats = 1;
    desc.name = "GTASA_PORT_TEST_PAD_EXTRA";
    if (SDL_JoystickAttachVirtualEx(&desc) < 0)
        fprintf(stderr, "test pad: %s\n", SDL_GetError());
    else
        fprintf(stderr, "test pad: attached a virtual joystick of type %s\n", typeName);
}

void AttachTestPad()
{
    SDL_VirtualJoystickDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1;
    desc.name = "GTASA_PORT_TEST_PAD";
    int device = SDL_JoystickAttachVirtualEx(&desc);
    if (device < 0 || !(testPad = SDL_JoystickOpen(device)))
        fprintf(stderr, "test pad: %s\n", SDL_GetError());
}

void DetachTestPad()
{
    if (!testPad)
        return;
    int device = DeviceIndexOf(SDL_JoystickInstanceID(testPad));
    SDL_JoystickClose(testPad);
    testPad = NULL;
    if (device >= 0 && SDL_JoystickDetachVirtual(device) != 0)
        fprintf(stderr, "test pad: %s\n", SDL_GetError());
}

void StartTestPads()
{
    const char *path = getenv("GTASA_PORT_TEST_PAD");
    if (!path || !*path)
        return;
    testPads = true;
    if (const char *extra = getenv("GTASA_PORT_TEST_PAD_EXTRA")) {
        std::string list = extra;
        size_t start = 0;
        while (start <= list.size()) {
            size_t end = list.find(',', start);
            if (end == std::string::npos)
                end = list.size();
            if (end > start)
                AttachTestJoystick(list.substr(start, end - start).c_str());
            start = end + 1;
        }
    }
    AttachTestPad();
    testPadFile = open(path, O_RDONLY | O_NONBLOCK);
    if (testPadFile < 0)
        fprintf(stderr, "test pad: %s: %s\n", path, strerror(errno));
}

// ---- the touch overlay's controller (Android) ----
//
// The port's on-screen pad is a game controller the game really sees, not a keyboard in disguise: SDL's virtual
// joystick API makes one with a game controller's axes and buttons, and the Java overlay feeds it. GTA San Andreas PC
// then runs in its console mode (its joypad control configuration, menus and all) with no physical controller
// plugged in, and the right stick turns the camera as on a PlayStation.
static SDL_Joystick *touchPad;
static bool touchPadStickLogged;
static bool touchPadButtonLogged;

// SDL controller axis and button numbers, as SDL_GameControllerAxis and SDL_GameControllerButton have them
extern "C" void PortVirtualPadAttach()
{
    if (touchPad)
        return;
    SDL_VirtualJoystickDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.nhats = 1;
    desc.name = "Phone Controls";
    int device = SDL_JoystickAttachVirtualEx(&desc);
    if (device < 0) {
        fprintf(stderr, "touch pad: %s\n", SDL_GetError());
        return;
    }
    touchPad = SDL_JoystickOpen(device);
    if (!touchPad) {
        fprintf(stderr, "touch pad: %s\n", SDL_GetError());
        return;
    }
    fprintf(stderr, "touch pad: %s attached (pad %d)\n", SDL_JoystickName(touchPad), device);
}

extern "C" void PortVirtualPadAxis(int axis, int value)
{
    if (touchPad && axis >= 0 && axis < SDL_CONTROLLER_AXIS_MAX) {
        if (!touchPadStickLogged && value != 0) {
            touchPadStickLogged = true;
            fprintf(stderr, "touch pad: first stick movement (axis %d = %d)\n", axis, value);
        }
        SDL_JoystickSetVirtualAxis(touchPad, axis, (Sint16)value);
    }
}

extern "C" void PortVirtualPadButton(int button, int down)
{
    if (touchPad && button >= 0 && button < SDL_CONTROLLER_BUTTON_MAX) {
        if (!touchPadButtonLogged && down) {
            touchPadButtonLogged = true;
            fprintf(stderr, "touch pad: first button press (button %d)\n", button);
        }
        SDL_JoystickSetVirtualButton(touchPad, button, down ? 1 : 0);
    }
}

extern "C" void PortVirtualPadHat(int value)
{
    if (touchPad)
        SDL_JoystickSetVirtualHat(touchPad, 0, (Uint8)value);
}

pthread_mutex_t screenshotLock = PTHREAD_MUTEX_INITIALIZER;
std::string screenshotPath;

void RequestScreenshot(const char *path)
{
    pthread_mutex_lock(&screenshotLock);
    screenshotPath = path;
    pthread_mutex_unlock(&screenshotLock);
}

// a test pad file's `key <SDL key name> <0|1>`: a key pressed or released, as from the keyboard, for runs with no X
// server to send keys through (the offscreen driver on a GPU); names with spaces as SDL_GetKeyFromName takes them
// with underscores (Left_Shift) (#4681)
void PushTestKey(const char *line)
{
    char name[32];
    int down;
    if (sscanf(line, "key %31s %d", name, &down) != 2)
        return;
    for (char *c = name; *c; c++)
        if (*c == '_')
            *c = ' ';
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    event.key.keysym.sym = SDL_GetKeyFromName(name);
    event.key.keysym.scancode = SDL_GetScancodeFromKey(event.key.keysym.sym);
    if (event.key.keysym.sym == SDLK_UNKNOWN)
        fprintf(stderr, "test pad: no key %s\n", name);
    else
        SDL_PushEvent(&event);
}

// a test pad file's "mode <n>", taken by osw_linux.cpp's loop (PortTakeTestModeRequest)
int testMode = -1;

void ReadTestPad()
{
    if (testPadFile < 0)
        return;
    char buffer[256];
    ssize_t length;
    while ((length = read(testPadFile, buffer, sizeof(buffer))) > 0) {
        testPadLine.append(buffer, length);
        size_t end;
        while ((end = testPadLine.find('\n')) != std::string::npos) {
            char what[16], type[16];
            int which, value;
            std::string line = testPadLine.substr(0, end);
            testPadLine.erase(0, end + 1);
            int fields = sscanf(line.c_str(), "%15s %d %d", what, &which, &value);
            if (getenv("GTASA_PORT_TRACE"))
                fprintf(stderr, "test pad: %s\n", line.c_str());
            if (fields == 3 && !strcmp(what, "axis") && testPad)
                SDL_JoystickSetVirtualAxis(testPad, which, (Sint16)value);
            else if (fields == 3 && !strcmp(what, "button") && testPad)
                SDL_JoystickSetVirtualButton(testPad, which, (Uint8)value);
            else if (fields >= 1 && !strcmp(what, "screenshot"))
                RequestScreenshot(line.c_str() + strlen("screenshot "));
            else if (fields >= 1 && !strcmp(what, "key"))
                PushTestKey(line.c_str());
            else if (fields >= 2 && !strcmp(what, "mode"))
                testMode = which;
            else if (fields >= 1 && !strcmp(what, "detach"))
                DetachTestPad();
            else if (sscanf(line.c_str(), "attach %15s", type) == 1)
                AttachTestJoystick(type);
            else if (fields >= 1 && !strcmp(what, "attach") && !testPad)
                AttachTestPad();
        }
    }
}

// ---- pads ----

struct Pad
{
    SDL_Joystick *joystick;
    SDL_GameController *controller;  // or NULL: a joystick SDL has no mapping for
    SDL_JoystickID id;
};

std::vector<Pad> pads;

void ClosePads()
{
    for (size_t i = 0; i < pads.size(); i++) {
        if (pads[i].controller)
            SDL_GameControllerClose(pads[i].controller);
        else
            SDL_JoystickClose(pads[i].joystick);
    }
    pads.clear();
}

// a game controller's buttons as DirectInput numbers a PlayStation 2 pad's on a USB adapter, from 0: what PC's
// InitDefaultControlConfigJoyPad and the menus' button names are written for (1 circle, 2 cross, 3 square, 4 triangle,
// 5 L2, 6 R2, 7 L1, 8 R1, 9 select, 10 L3, 11 R3, 12 start, 13-16 the d-pad's up, right, down and left)
const SDL_GameControllerButton controllerButtons[] = {
    SDL_CONTROLLER_BUTTON_B,         SDL_CONTROLLER_BUTTON_A,          SDL_CONTROLLER_BUTTON_X,
    SDL_CONTROLLER_BUTTON_Y,         SDL_CONTROLLER_BUTTON_INVALID,    SDL_CONTROLLER_BUTTON_INVALID,
    SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_BACK,
    SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK, SDL_CONTROLLER_BUTTON_START,
    SDL_CONTROLLER_BUTTON_DPAD_UP,   SDL_CONTROLLER_BUTTON_DPAD_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
    SDL_CONTROLLER_BUTTON_DPAD_LEFT,
};
const int NUM_CONTROLLER_BUTTONS = sizeof(controllerButtons) / sizeof(controllerButtons[0]);

// the triggers are buttons 5 and 6 (L2, R2) past CapturePad's 0.3 of their travel
const int TRIGGER_PRESSED = 32767 * 3 / 10;

// Whether SDL's joystick at a device index is one DirectInput's DI8DEVCLASS_GAMECTRL would give (#4644): a game
// controller SDL has a mapping for, or a joystick of a game device's type (a gamepad, wheel, flight or arcade stick,
// throttle, dance pad, guitar, drum kit). SDL lists every input device with joystick-like controls, so a keyboard's or
// mouse's HID "System Control"/"Consumer Control" interface shows up as a joystick of unknown type: it isn't offered.
// With the test pads only virtual devices are (no real device is opened). Else why it isn't, for the log.
const char *NotAGameController(int index)
{
    if (testPads && !SDL_JoystickIsVirtual(index))
        return "not a virtual pad ($GTASA_PORT_TEST_PAD)";
    if (SDL_IsGameController(index))
        return NULL;
    if (SDL_JoystickGetDeviceType(index) != SDL_JOYSTICK_TYPE_UNKNOWN)
        return NULL;
    return "not a game controller and of unknown type (a keyboard's or mouse's control interface?)";
}

bool IsPad(SDL_JoystickID id)
{
    for (size_t i = 0; i < pads.size(); i++) {
        if (pads[i].id == id)
            return true;
    }
    return false;
}

}  // namespace

bool PortWindowInitialise()
{
#if defined(__ANDROID__)
    // A phone's accelerometer is not a game controller: SDL otherwise lists it as a
    // joystick named "Android Accelerometer", whose X and Y axes the game's pad code
    // could read as a stick, moving the player with nobody touching the screen.
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
    // The on-screen pad turns touches into the game's keys and relative mouse counts
    // itself. SDL's synthetic mouse events from a touch would add a second, absolute
    // pointer behind it (a tap would fire the weapon and move the camera).
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return false;
    }
    // SDL drops a pad's button presses while none of the app's windows has keyboard focus, as PC's DISCL_FOREGROUND
    // pads read nothing in the background, and players keep that. A test pad's run often has no focus (a locked Mac
    // screen, a display with no window manager), so its presses would be lost while its `key` lines, pushed as
    // events, still arrive: the test pads get background events
    if (getenv("GTASA_PORT_TEST_PAD") && *getenv("GTASA_PORT_TEST_PAD"))
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) != 0)
        fprintf(stderr, "SDL_InitSubSystem (pads): %s\n", SDL_GetError());
    eventThread = pthread_self();
#if defined(__ANDROID__)
    SDL_AddEventWatch(AndroidBackgroundWatch, NULL);
#endif
    pumpTrace = getenv("GTASA_PORT_TRACE") != NULL;
    StartTestPads();
#if defined(__ANDROID__)
    // The on-screen pad is always a pad, never a keyboard: the game starts in its console (joypad) mode even with no
    // controller plugged in, and the overlay feeds this one through JNI (TouchControlsView).
    PortVirtualPadAttach();
#endif
    // the game reads keys, not text (osw.cpp has no WM_CHAR): no input method in between
    SDL_StopTextInput();
    if (getenv("GTASA_PORT_TRACE")) {
        SDL_version linked;
        SDL_GetVersion(&linked);
        fprintf(stderr, "SDL2: %d.%d.%d, video driver %s\n", linked.major, linked.minor, linked.patch,
                SDL_GetCurrentVideoDriver());
    }
    return true;
}

void PortWindowShutdown()
{
#if defined(__ANDROID__)
    SDL_DelEventWatch(AndroidBackgroundWatch, NULL);
    if (androidBackgroundWait) {
        androidBackgroundWait = false;
        PortHangWaitForUser(false);
    }
#endif
    if (pumpTrace && longestGapUntil)
        fprintf(stderr, "SDL2: longest gap between event pumps %.0f ms, until %s\n", longestGap / 1e6, longestGapUntil);
    ClosePads();
    if (testPad)
        SDL_JoystickClose(testPad);
    testPad = NULL;
    if (touchPad)
        SDL_JoystickClose(touchPad);
    touchPad = NULL;
    if (testPadFile >= 0)
        close(testPadFile);
    testPadFile = -1;
    SDL_Quit();
}

namespace {

// the sizes PC's mode list offers on a Windows desktop (4:3, 5:4, 16:10 and the wide ones a D3D9 adapter lists), for
// displays that list fewer modes than that: Wayland and Xvfb give only the desktop's
const int standardSizes[][2] = {
    {640, 480},   {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},  {1280, 768},  {1280, 800},
    {1280, 960},  {1280, 1024}, {1360, 768},  {1366, 768},  {1440, 900},  {1600, 900},  {1600, 1200},
    {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}, {3840, 2160},
};

void AddMode(PortVideoMode *modes, int &count, int maxModes, int width, int height, int refreshRate)
{
    if (width < 640 || height < 480 || count >= maxModes)
        return;
    for (int i = 0; i < count; i++)
        if (modes[i].width == width && modes[i].height == height)
            return;
    // in a D3D9 adapter's order: by width, then height
    int at = count;
    while (at > 0 && (modes[at - 1].width > width || (modes[at - 1].width == width && modes[at - 1].height > height)))
        at--;
    for (int i = count; i > at; i--)
        modes[i] = modes[i - 1];
    modes[at].width = width;
    modes[at].height = height;
    modes[at].depth = 32;
    modes[at].fullScreen = true;
    modes[at].refreshRate = refreshRate;
    count++;
}

}  // namespace

// The display's own modes, and the standard sizes up to the desktop's. Every one is full-screen as on PC, where the
// game only offers exclusive modes; the window shows it on the desktop's full screen (SDL_WINDOW_FULLSCREEN_DESKTOP),
// with no mode change, and the renderer scales the game's back buffer to it. $GTASA_PORT_WINDOWED keeps it a window of
// the mode's size instead.
int PortWindowGetVideoModes(PortVideoMode *modes, int maxModes)
{
    int count = 0;
    int display = window ? SDL_GetWindowDisplayIndex(window) : chosenDisplay;
    SDL_DisplayMode desktop;
    if (SDL_GetDesktopDisplayMode(display, &desktop) != 0) {
        fprintf(stderr, "SDL_GetDesktopDisplayMode: %s\n", SDL_GetError());
        desktop.w = 800;
        desktop.h = 600;
        desktop.refresh_rate = 60;
    }
    int total = SDL_GetNumDisplayModes(display);
    for (int i = 0; i < total; i++) {
        SDL_DisplayMode mode;
        if (SDL_GetDisplayMode(display, i, &mode) == 0)
            AddMode(modes, count, maxModes, mode.w, mode.h, mode.refresh_rate);
    }
    for (unsigned i = 0; i < sizeof(standardSizes) / sizeof(standardSizes[0]); i++)
        if (standardSizes[i][0] <= desktop.w && standardSizes[i][1] <= desktop.h)
            AddMode(modes, count, maxModes, standardSizes[i][0], standardSizes[i][1], desktop.refresh_rate);
    if (getenv("GTASA_PORT_TRACE")) {
        fprintf(stderr, "SDL2: desktop %dx%d, %d display modes; the game's:", desktop.w, desktop.h, total);
        for (int i = 0; i < count; i++)
            fprintf(stderr, " %dx%d", modes[i].width, modes[i].height);
        fprintf(stderr, "\n");
    }
    return count;
}

namespace {

// why PortWindowCreate last failed (#4745)
std::string lastError;

// the game's window, made for Vulkan or for GL (depthStencil: the GL config with 24-bit depth and 8-bit stencil)
SDL_Window *MakeWindow(const char *title, int width, int height, bool fullScreen, bool depthStencil)
{
    Uint32 flags = SDL_WINDOW_HIDDEN | (fullScreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    if (vulkanWindow)
        // the Vulkan backend's (#4685, #4687): its surface on the window, made by the backend
        flags |= SDL_WINDOW_VULKAN;
#if defined(__APPLE__)
    else if (metalWindow)
        // the Metal backend's (#4680): a Metal view, its layer drawn by the backend; at the display's pixels
        flags |= SDL_WINDOW_METAL | SDL_WINDOW_ALLOW_HIGHDPI;
#endif
    else if (!plainWindow) {
        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, depthStencil ? 24 : 0);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, depthStencil ? 8 : 0);
        flags |= SDL_WINDOW_OPENGL;
    }
    // the test runs' offscreen driver (a GPU with no display): its window's EGL surface is a pbuffer made at the size
    // the window is created at and never resized, so a later mode (800x600 windowed, the desktop's 1024x768 full
    // screen) would draw into a 640x480 corner (#4701). The window is made at the desktop's size, the largest mode,
    // then sized as asked: the surface holds any mode, and the drawable size is the window's, its lower left corner,
    // where the swap draws and a window screenshot reads
    const char *driver = SDL_GetCurrentVideoDriver();
    SDL_DisplayMode desktop;
    const bool offscreen = driver && strcmp(driver, "offscreen") == 0 &&
                           SDL_GetDesktopDisplayMode(chosenDisplay, &desktop) == 0 &&
                           (desktop.w > width || desktop.h > height);
    SDL_Window *made = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED_DISPLAY(chosenDisplay),
                                        SDL_WINDOWPOS_CENTERED_DISPLAY(chosenDisplay),
                                        offscreen && desktop.w > width ? desktop.w : width,
                                        offscreen && desktop.h > height ? desktop.h : height, flags);
    if (made && offscreen) {
        SDL_SetWindowSize(made, width, height);
        if (getenv("GTASA_PORT_TRACE"))
            fprintf(stderr, "SDL2: offscreen surface %dx%d for a %dx%d window\n", desktop.w > width ? desktop.w : width,
                    desktop.h > height ? desktop.h : height, width, height);
    }
    return made;
}

// ---- the GL context's start (#4745): SDL's GL paths tried in turn, and the context checked before it's taken ----

typedef const unsigned char *(*GetStringFunction)(unsigned);
typedef unsigned (*GetErrorFunction)();
typedef void (*ClearColorFunction)(float, float, float, float);
typedef void (*ClearFunction)(unsigned);
typedef void (*GenFunction)(int, unsigned *);
typedef void (*BindFunction)(unsigned, unsigned);
typedef void (*StorageFunction)(unsigned, unsigned, int, int);
typedef void (*AttachFunction)(unsigned, unsigned, unsigned, unsigned);
typedef unsigned (*StatusFunction)(unsigned);
typedef void (*ReadPixelsFunction)(int, int, int, int, unsigned, unsigned, void *);
typedef void (*ViewportFunction)(int, int, int, int);

bool IsSoftwareRenderer(const char *renderer)
{
    return renderer && (strstr(renderer, "llvmpipe") || strstr(renderer, "softpipe") || strstr(renderer, "swrast") ||
                        strstr(renderer, "Software Rasterizer"));
}

// The context just made, current on this thread: it must answer glGetString, give GL ES 3.0's glBlitFramebuffer if the
// window has no depth and stencil of its own (the back buffer then has them, rwmbr_gl.cpp), and draw: a framebuffer
// cleared to green must read back green (a context of a vendor library that loads but has no driver behind it draws
// nothing, which is a black window). Else false with why. What it is goes to the diagnostics line.
bool CheckGLContext(bool depthStencil, std::string &why)
{
    GetStringFunction getString = (GetStringFunction)SDL_GL_GetProcAddress("glGetString");
    GetErrorFunction getError = (GetErrorFunction)SDL_GL_GetProcAddress("glGetError");
    if (!getString || !getError) {
        why = "the context has no glGetString";
        return false;
    }
    const char *version = (const char *)getString(0x1f02);   // GL_VERSION
    const char *vendor = (const char *)getString(0x1f00);    // GL_VENDOR
    const char *renderer = (const char *)getString(0x1f01);  // GL_RENDERER
    if (!version) {
        char text[64];
        snprintf(text, sizeof(text), "glGetString(GL_VERSION) gives nothing (GL error 0x%x)", getError());
        why = text;
        return false;
    }
    int major = 0, minor = 0;
    if (sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2)
        major = 2;
    bool blit = major >= 3 && SDL_GL_GetProcAddress("glBlitFramebuffer");
    if (!blit && !depthStencil) {
        why = std::string("no depth and stencil in the window's config and no GL ES 3.0 glBlitFramebuffer (") +
              version + ") for a back buffer with them";
        return false;
    }

    // the draw test: a 4x4 RGBA4 renderbuffer (GL ES 2.0 core) cleared to green and read back
    GenFunction genFramebuffers = (GenFunction)SDL_GL_GetProcAddress("glGenFramebuffers");
    GenFunction genRenderbuffers = (GenFunction)SDL_GL_GetProcAddress("glGenRenderbuffers");
    GenFunction deleteFramebuffers = (GenFunction)SDL_GL_GetProcAddress("glDeleteFramebuffers");
    GenFunction deleteRenderbuffers = (GenFunction)SDL_GL_GetProcAddress("glDeleteRenderbuffers");
    BindFunction bindFramebuffer = (BindFunction)SDL_GL_GetProcAddress("glBindFramebuffer");
    BindFunction bindRenderbuffer = (BindFunction)SDL_GL_GetProcAddress("glBindRenderbuffer");
    StorageFunction storage = (StorageFunction)SDL_GL_GetProcAddress("glRenderbufferStorage");
    AttachFunction attach = (AttachFunction)SDL_GL_GetProcAddress("glFramebufferRenderbuffer");
    StatusFunction status = (StatusFunction)SDL_GL_GetProcAddress("glCheckFramebufferStatus");
    ClearColorFunction clearColor = (ClearColorFunction)SDL_GL_GetProcAddress("glClearColor");
    ClearFunction clear = (ClearFunction)SDL_GL_GetProcAddress("glClear");
    ReadPixelsFunction readPixels = (ReadPixelsFunction)SDL_GL_GetProcAddress("glReadPixels");
    ViewportFunction viewport = (ViewportFunction)SDL_GL_GetProcAddress("glViewport");
    const char *drawTest = "not run";
    if (genFramebuffers && genRenderbuffers && deleteFramebuffers && deleteRenderbuffers && bindFramebuffer &&
        bindRenderbuffer && storage && attach && status && clearColor && clear && readPixels && viewport) {
        unsigned framebuffer = 0, colour = 0;
        genFramebuffers(1, &framebuffer);
        genRenderbuffers(1, &colour);
        bindRenderbuffer(0x8d41, colour);              // GL_RENDERBUFFER
        storage(0x8d41, 0x8056, 4, 4);                 // GL_RGBA4
        bindFramebuffer(0x8d40, framebuffer);          // GL_FRAMEBUFFER
        attach(0x8d40, 0x8ce0, 0x8d41, colour);        // GL_COLOR_ATTACHMENT0
        if (status(0x8d40) == 0x8cd5) {                // GL_FRAMEBUFFER_COMPLETE
            unsigned char pixel[4] = {0x55, 0x55, 0x55, 0x55};
            viewport(0, 0, 4, 4);
            clearColor(0.0f, 1.0f, 0.0f, 1.0f);
            clear(0x4000);                             // GL_COLOR_BUFFER_BIT
            readPixels(1, 1, 1, 1, 0x1908, 0x1401, pixel);  // GL_RGBA, GL_UNSIGNED_BYTE
            if (pixel[0] > 0x20 || pixel[1] < 0xe0 || pixel[2] > 0x20) {
                char text[160];
                snprintf(text, sizeof(text), "the context doesn't draw: a framebuffer cleared to green reads back "
                         "%02x%02x%02x (GL error 0x%x)", pixel[0], pixel[1], pixel[2], getError());
                why = text;
            } else
                drawTest = "ok";
        } else
            drawTest = "skipped (an RGBA4 framebuffer isn't complete)";
        bindFramebuffer(0x8d40, 0);
        bindRenderbuffer(0x8d41, 0);
        deleteFramebuffers(1, &framebuffer);
        deleteRenderbuffers(1, &colour);
        clearColor(0.0f, 0.0f, 0.0f, 0.0f);
        while (getError() != 0) {
        }
        if (!why.empty())
            return false;
    }
    bool software = IsSoftwareRenderer(renderer);
    PortDiagnosticsSetGL(software, "%s, %s, %s%s%s", version, vendor ? vendor : "?", renderer ? renderer : "?",
                         blit ? "" : ", no GL ES 3.0 blit (drawn unscaled)", software ? ", software rendering" : "");
    if (getenv("GTASA_PORT_TRACE"))
        fprintf(stderr, "SDL2: GL context %s / %s / %s, draw test %s\n", version, vendor, renderer, drawTest);
    if (software)
        fprintf(stderr, "renderer: OpenGL renders in software (%s): no GPU driver for this %d-bit build was found, so "
                "the game will be slow (docs/linux-port.md#troubleshooting)\n", renderer, (int)sizeof(void *) * 8);
    if (!blit)
        fprintf(stderr, "renderer: %s has no GL ES 3.0 glBlitFramebuffer: the game is drawn unscaled, bottom left\n",
                version);
    return true;
}

// the X11 GL API SDL's video device was made with ("1": EGL, "0": SDL's default, GLX where it gives GL ES, else EGL):
// SDL reads the hint as it makes the device, so another one needs the video subsystem started again
std::string deviceEgl;

// One of SDL's GL paths: the video driver (NULL: as it is), X11's EGL ("1") or SDL's default ("0"), and the GL config
// with or without depth and stencil. The window and its checked context, or false with why
bool TryGLPath(const char *title, int width, int height, bool fullScreen, const char *driver, const char *forceEgl,
               bool depthStencil, std::string &why)
{
    const char *now = SDL_GetCurrentVideoDriver();
    std::string current = now ? now : "";
    std::string wanted = driver ? driver : current;
    if (wanted != current || deviceEgl != forceEgl) {
        // over the environment's SDL_VIDEO_X11_FORCE_EGL
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_X11_FORCE_EGL, forceEgl, SDL_HINT_OVERRIDE);
        SDL_VideoQuit();
        if (SDL_VideoInit(wanted.empty() ? NULL : wanted.c_str()) != 0) {
            why = std::string("SDL_VideoInit: ") + SDL_GetError();
            if (SDL_VideoInit(current.empty() ? NULL : current.c_str()) != 0)
                fprintf(stderr, "SDL2: video driver %s again: %s\n", current.c_str(), SDL_GetError());
            return false;
        }
        deviceEgl = forceEgl;
        chosenDisplay = chosenDisplay < SDL_GetNumVideoDisplays() ? chosenDisplay : 0;
    }
    window = MakeWindow(title, width, height, fullScreen, depthStencil);
    if (!window) {
        why = std::string("SDL_CreateWindow: ") + SDL_GetError();
        return false;
    }
    context = SDL_GL_CreateContext(window);
    if (!context) {
        why = std::string("SDL_GL_CreateContext: ") + SDL_GetError();
    } else if (SDL_GL_MakeCurrent(window, context) != 0) {
        why = std::string("SDL_GL_MakeCurrent: ") + SDL_GetError();
    } else if (CheckGLContext(depthStencil, why))
        return true;
    if (context)
        SDL_GL_DeleteContext(context);
    context = NULL;
    SDL_DestroyWindow(window);
    window = NULL;
    return false;
}

// The GL window and context: SDL's own path first; then, as each can fail where another works (a 32-bit libglvnd with
// no 32-bit vendor library for GLX or for EGL, an EGL that has no X11 or Wayland platform), X11's other GL API (EGL for
// GLX, or GLX for EGL), the other window system (Wayland for X11 or X11 for Wayland, when its display is there), and a
// config with no depth and stencil (the back buffer has its own when GL ES 3.0's blit is there). Each path tried and
// why it failed is kept for the message (lastError)
bool StartGL(const char *title, int width, int height, bool fullScreen)
{
    const char *driver = SDL_GetCurrentVideoDriver();
    std::string original = driver ? driver : "";
    const char *forced = SDL_GetHint(SDL_HINT_VIDEO_X11_FORCE_EGL);
    bool x11 = original == "x11";
    bool egl = forced && atoi(forced) != 0;
    deviceEgl = egl ? "1" : "0";
    struct Path
    {
        std::string driver;    // empty: the original
        const char *forceEgl;  // NULL: as it was (the environment's SDL_VIDEO_X11_FORCE_EGL, or SDL's default)
        bool depthStencil;
        const char *label;
    };
    std::vector<Path> paths;
    Path first = {"", NULL, true, ""};
    paths.push_back(first);
    if (!getenv("GTASA_PORT_GL_ONE_PATH")) {
        if (x11) {
            Path other = {"", egl ? "0" : "1", true, egl ? "GLX" : "EGL"};
            paths.push_back(other);
        }
        if (x11 && getenv("WAYLAND_DISPLAY")) {
            Path wayland = {"wayland", NULL, true, ""};
            paths.push_back(wayland);
        } else if (original == "wayland" && getenv("DISPLAY")) {
            Path glx = {"x11", "0", true, "GLX"}, eglX11 = {"x11", "1", true, "EGL"};
            paths.push_back(eglX11);
            paths.push_back(glx);
        }
        Path noDepth = {original, NULL, false, "no depth/stencil"};
        paths.push_back(noDepth);
    }
    lastError.clear();
    for (size_t i = 0; i < paths.size(); i++) {
        const Path &path = paths[i];
        std::string why;
        // the path's name: the video driver, and X11's GL API
        const char *driverName = path.driver.empty() ? original.c_str() : path.driver.c_str();
        std::string name = driverName[0] ? driverName : "?";
        if (path.label[0])
            name += std::string(" (") + path.label + ")";
        else if (strcmp(driverName, "x11") == 0)
            name += egl ? " (EGL)" : " (SDL's choice of GLX or EGL)";
        const char *forceEgl = path.forceEgl ? path.forceEgl : egl ? "1" : "0";
        if (TryGLPath(title, width, height, fullScreen, path.driver.empty() ? NULL : path.driver.c_str(), forceEgl,
                      path.depthStencil, why)) {
            if (i > 0)
                fprintf(stderr, "SDL2: GL started on %s, after: %s\n", name.c_str(), lastError.c_str());
            return true;
        }
        fprintf(stderr, "SDL2: GL on %s: %s\n", name.c_str(), why.c_str());
        if (!lastError.empty())
            lastError += "; ";
        lastError += name + ": " + why;
    }
    // back as it was, for the message box
    const char *now = SDL_GetCurrentVideoDriver();
    if (!original.empty() && (!now || original != now || deviceEgl != (egl ? "1" : "0"))) {
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_X11_FORCE_EGL, egl ? "1" : "0", SDL_HINT_OVERRIDE);
        SDL_VideoQuit();
        SDL_VideoInit(original.c_str());
        deviceEgl = egl ? "1" : "0";
    }
    return false;
}

}  // namespace

void *PortWindowCreate(const char *title, int width, int height, bool fullScreen)
{
    lastError.clear();
    windowFullScreen = fullScreen;
#if defined(__APPLE__)
    if (metalWindow) {
        window = MakeWindow(title, width, height, fullScreen, false);
        if (window)
            metalView = SDL_Metal_CreateView(window);
        if (!window || !metalView) {
            lastError = std::string(window ? "SDL_Metal_CreateView: " : "SDL_CreateWindow: ") + SDL_GetError();
            fprintf(stderr, "%s\n", lastError.c_str());
            if (window)
                SDL_DestroyWindow(window);
            window = NULL;
        }
        return window;
    }
#endif
    if (plainWindow) {
        window = MakeWindow(title, width, height, fullScreen, false);
        if (!window) {
            lastError = std::string("SDL_CreateWindow: ") + SDL_GetError();
            fprintf(stderr, "%s\n", lastError.c_str());
        }
        return window;
    }
    if (vulkanWindow) {
        window = MakeWindow(title, width, height, fullScreen, true);
        if (!window) {
            // SDL couldn't load the Vulkan loader, or no driver gives the window system's surface: most often no Vulkan
            // driver of this build's architecture is installed
            char text[512];
            snprintf(text, sizeof(text), "SDL can't make a Vulkan window (no Vulkan driver for this %d-bit build?): %s",
                     (int)sizeof(void *) * 8, SDL_GetError());
            lastError = text;
            fprintf(stderr, "SDL_CreateWindow: %s\n", lastError.c_str());
        }
        return window;
    }
    if (!StartGL(title, width, height, fullScreen)) {
        PortDiagnosticsSetGL(false, "failed: %s", lastError.c_str());
        return NULL;
    }
    return window;
}

const char *PortWindowLastError() { return lastError.c_str(); }

void PortWindowSetDisplay(int display)
{
    chosenDisplay = display >= 0 && display < SDL_GetNumVideoDisplays() ? display : 0;
}

int PortWindowGetNumDisplays()
{
    int count = SDL_GetNumVideoDisplays();
    return count > 0 ? count : 1;
}

void PortWindowGetDisplayName(int display, char *name, unsigned size)
{
    const char *sdlName = SDL_GetDisplayName(display);
    SDL_DisplayMode desktop;
    if (SDL_GetDesktopDisplayMode(display, &desktop) == 0)
        snprintf(name, size, "%d: %s (%dx%d)", display + 1, sdlName ? sdlName : "Display", desktop.w, desktop.h);
    else
        snprintf(name, size, "%d: %s", display + 1, sdlName ? sdlName : "Display");
}

void PortWindowUseVulkan(bool vulkan) { vulkanWindow = vulkan; }

void PortWindowUseMetal(bool metal) { metalWindow = metal; }

void *PortWindowMetalLayer()
{
#if defined(__APPLE__)
    return metalView ? SDL_Metal_GetLayer(metalView) : NULL;
#else
    return NULL;
#endif
}

void PortWindowSetVideoMode(const PortVideoMode &mode)
{
    if (!window)
        return;
    bool fullScreen = mode.fullScreen && !getenv("GTASA_PORT_WINDOWED");
    if (!fullScreen) {
        if (windowFullScreen)
            SDL_SetWindowFullscreen(window, 0);
        SDL_SetWindowSize(window, mode.width, mode.height);
        int display = SDL_GetWindowDisplayIndex(window);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    } else if (!windowFullScreen && SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP) != 0)
        fprintf(stderr, "SDL_SetWindowFullscreen: %s\n", SDL_GetError());
    windowFullScreen = fullScreen;
    gameWidth = mode.width;
    gameHeight = mode.height;
    if (getenv("GTASA_PORT_TRACE"))
        fprintf(stderr, "SDL2: mode %dx%d, %s\n", mode.width, mode.height, fullScreen ? "full screen" : "windowed");
}

void PortWindowShow()
{
    if (window)
        SDL_ShowWindow(window);
}

void PortWindowDestroy()
{
    if (context)
        SDL_GL_DeleteContext(context);
    context = NULL;
#if defined(__APPLE__)
    if (metalView)
        SDL_Metal_DestroyView(metalView);
    metalView = NULL;
#endif
    if (window)
        SDL_DestroyWindow(window);
    window = NULL;
}

void PortWindowSetTitle(const char *title)
{
    if (window)
        SDL_SetWindowTitle(window, title);
}

// a pump at most every 100 ms (a few of the loading screens' frames at vsync), so it costs next to nothing
void PortWindowKeepAlive(const char *where)
{
#if defined(__ANDROID__)
    if (handingOffContext)
        return;
#endif
    if (!pthread_equal(pthread_self(), eventThread) || PortNanoseconds() - lastPump < 100000000ull)
        return;
    SDL_PumpEvents();
    NotePump(where);
}

bool PortWindowPollEvent(PortEvent *event)
{
    NotePump("MessageLoop");
    ReadTestPad();
    SDL_Event sdl;
    while (SDL_PollEvent(&sdl)) {
        memset(event, 0, sizeof(*event));
        switch (sdl.type) {
#if defined(__ANDROID__)
        case SDL_APP_WILLENTERBACKGROUND:
        case SDL_APP_DIDENTERBACKGROUND:
        case SDL_APP_WILLENTERFOREGROUND:
        case SDL_APP_DIDENTERFOREGROUND:
            fprintf(stderr, "android lifecycle: SDL event %u\n", (unsigned)sdl.type);
            // PollEvent returns after SDL's EGL restoration, unlike the event watch.
            if (sdl.type == SDL_APP_DIDENTERFOREGROUND) {
                if (androidBackgroundWait) {
                    androidBackgroundWait = false;
                    PortHangWaitForUser(false);
                }
                // Vulkan does not require an EGL context to resume its render worker.
                if (vulkanWindow || (context && SDL_GL_GetCurrentContext() == context)) {
                    if (PortRendererResumeWorker())
                        fprintf(stderr, "android lifecycle: render worker restarted\n");
                } else {
                    fprintf(stderr, "android lifecycle: EGL context mismatch; worker not restarted\n");
                }
            }
            break;
#endif
        case SDL_QUIT:
            event->type = PORT_EVENT_QUIT;
            return true;
        case SDL_WINDOWEVENT:
            switch (sdl.window.event) {
            case SDL_WINDOWEVENT_FOCUS_GAINED:
            case SDL_WINDOWEVENT_FOCUS_LOST:
                event->type = PORT_EVENT_FOCUS;
                event->down = sdl.window.event == SDL_WINDOWEVENT_FOCUS_GAINED;
                return true;
            case SDL_WINDOWEVENT_MINIMIZED:
            case SDL_WINDOWEVENT_RESTORED:
                event->type = PORT_EVENT_MINIMISED;
                event->down = sdl.window.event == SDL_WINDOWEVENT_MINIMIZED;
                return true;
            case SDL_WINDOWEVENT_SIZE_CHANGED:
                // full screen, the window is the desktop's size and the camera keeps the mode's
                if (windowFullScreen)
                    break;
                event->type = PORT_EVENT_RESIZE;
                event->x = sdl.window.data1;
                event->y = sdl.window.data2;
                return true;
            }
            break;
        case SDL_KEYDOWN:
        case SDL_KEYUP:
            if (sdl.key.repeat)
                break;
            event->type = PORT_EVENT_KEY;
            event->down = sdl.type == SDL_KEYDOWN;
            event->key = TranslateKey(sdl.key.keysym);
            return true;
        case SDL_MOUSEMOTION: {
            // WM_MOUSEMOVE's position is in the client area, which on PC is the mode's size
            event->type = PORT_EVENT_MOUSE_MOVE;
            event->x = sdl.motion.x;
            event->y = sdl.motion.y;
            int x, y, width, height;
            if (GameRect(&x, &y, &width, &height)) {
                event->x = (int)((long long)(event->x - x) * gameWidth / width);
                event->y = (int)((long long)(event->y - y) * gameHeight / height);
            }
            return true;
        }
        case SDL_MOUSEWHEEL:
            // DirectInput's lZ is in WHEEL_DELTA units (120 a notch)
            wheelSinceRead += sdl.wheel.y * 120;
            break;
        // hot-plug (#4641): a pad offered to the game was unplugged, or a game controller that isn't one yet was
        // plugged in (SDL also sends these for the devices there at start, which are pads already)
        case SDL_JOYDEVICEADDED:
            if (NotAGameController(sdl.jdevice.which) ||
                IsPad(SDL_JoystickGetDeviceInstanceID(sdl.jdevice.which))) {
                if (getenv("GTASA_PORT_TRACE"))
                    fprintf(stderr, "SDL2: joystick %s plugged in, not a new pad\n",
                            SDL_JoystickNameForIndex(sdl.jdevice.which));
                break;
            }
            fprintf(stderr, "SDL2: %s plugged in\n", SDL_JoystickNameForIndex(sdl.jdevice.which));
            event->type = PORT_EVENT_PADS_CHANGED;
            return true;
        case SDL_JOYDEVICEREMOVED:
            if (!IsPad(sdl.jdevice.which))
                break;
            fprintf(stderr, "SDL2: a pad was unplugged\n");
            event->type = PORT_EVENT_PADS_CHANGED;
            return true;
        }
    }
    return false;
}

void PortWindowWarpMouse(int x, int y)
{
#if defined(__ANDROID__)
    // Android has no cursor to move, and SDL has no driver-side warp there: SDL_WarpMouseInWindow would come back as
    // an absolute motion event. The game warps the mouse to the middle of the screen every frame (Main.cpp's Idle),
    // so each warp would add the distance from there as a mouse delta, and the camera would get the look movement
    // again negated on the next frame (the follow camera shaking instead of turning). The touch pad sends relative
    // motion already, and the game only reads it through SDL_GetRelativeMouseState, so leave the position alone.
    (void)x;
    (void)y;
    return;
#else
    if (!window)
        return;
    int left, top, width, height;
    if (GameRect(&left, &top, &width, &height)) {
        x = left + (int)((long long)x * width / gameWidth);
        y = top + (int)((long long)y * height / gameHeight);
    }
    SDL_WarpMouseInWindow(window, x, y);
#endif
}

void PortWindowShowCursor(bool show) { SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE); }

void PortWindowSetRelativeMouse(bool relative)
{
    if (SDL_SetRelativeMouseMode(relative ? SDL_TRUE : SDL_FALSE) != 0)
        fprintf(stderr, "SDL_SetRelativeMouseMode: %s\n", SDL_GetError());
    // what moved before the switch isn't the game's to read
    SDL_GetRelativeMouseState(NULL, NULL);
    if (getenv("GTASA_PORT_TRACE"))
        fprintf(stderr, "SDL2: mouse %s\n", relative ? "relative (DirectInput exclusive)" : "free");
}

void PortWindowGetMouseState(PortMouseState *state)
{
    Uint32 buttons = SDL_GetRelativeMouseState(&state->dx, &state->dy);
    state->wheel = wheelSinceRead;
    wheelSinceRead = 0;
    memset(state->buttons, 0, sizeof(state->buttons));
    // DirectInput's order: left, right, middle, then the two X buttons
    state->buttons[0] = (buttons & SDL_BUTTON_LMASK) ? 0x80 : 0;
    state->buttons[1] = (buttons & SDL_BUTTON_RMASK) ? 0x80 : 0;
    state->buttons[2] = (buttons & SDL_BUTTON_MMASK) ? 0x80 : 0;
    state->buttons[3] = (buttons & SDL_BUTTON_X1MASK) ? 0x80 : 0;
    state->buttons[4] = (buttons & SDL_BUTTON_X2MASK) ? 0x80 : 0;
}

int PortPadEnumerate()
{
    ClosePads();
    int total = SDL_NumJoysticks();
    // A virtual pad (the touch overlay's) comes first: the game reads pad 0, and it is the
    // one whose face buttons have the normal PlayStation mapping (its vendor and product
    // are 0, not a special controller's).
    std::vector<int> order;
    for (int i = 0; i < total; i++)
        if (SDL_JoystickIsVirtual(i))
            order.push_back(i);
    for (int i = 0; i < total; i++)
        if (!SDL_JoystickIsVirtual(i))
            order.push_back(i);
    for (size_t n = 0; n < order.size(); n++) {
        int i = order[n];
        if (const char *why = NotAGameController(i)) {
            fprintf(stderr, "SDL2: skipped joystick %d, %s (%04x:%04x, type %s): %s\n", i, SDL_JoystickNameForIndex(i),
                    SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i),
                    JoystickTypeName(SDL_JoystickGetDeviceType(i)), why);
            continue;
        }
        Pad pad;
        pad.controller = SDL_IsGameController(i) ? SDL_GameControllerOpen(i) : NULL;
        pad.joystick = pad.controller ? SDL_GameControllerGetJoystick(pad.controller) : SDL_JoystickOpen(i);
        if (!pad.joystick) {
            fprintf(stderr, "SDL2: pad %d: %s\n", i, SDL_GetError());
            continue;
        }
        pad.id = SDL_JoystickInstanceID(pad.joystick);
        pads.push_back(pad);
        fprintf(stderr, "SDL2: pad %d: %s (%04x:%04x, type %s), %s\n", (int)pads.size() - 1,
                SDL_JoystickName(pad.joystick), SDL_JoystickGetVendor(pad.joystick),
                SDL_JoystickGetProduct(pad.joystick), JoystickTypeName(SDL_JoystickGetType(pad.joystick)),
                pad.controller ? "a game controller" : "a joystick");
    }
    return (int)pads.size();
}

bool PortPadGetInfo(int index, PortPadInfo *info)
{
    if (index < 0 || index >= (int)pads.size())
        return false;
    const Pad &pad = pads[index];
    memset(info, 0, sizeof(*info));
    const char *name = SDL_JoystickName(pad.joystick);
    snprintf(info->name, sizeof(info->name), "%s", name ? name : "Joystick");
    info->vendor = SDL_JoystickGetVendor(pad.joystick);
    info->product = SDL_JoystickGetProduct(pad.joystick);
    if (pad.controller) {
        // the sticks as the adapter's X, Y (left) and Z, Rz (right): the pair osw.cpp's CapturePad reads for the
        // right stick
        info->axes = 1u << PORT_PAD_AXIS_X | 1u << PORT_PAD_AXIS_Y | 1u << PORT_PAD_AXIS_Z | 1u << PORT_PAD_AXIS_RZ;
        info->buttons = NUM_CONTROLLER_BUTTONS;
        info->povs = 0;
    } else {
        int axes = SDL_JoystickNumAxes(pad.joystick);
        for (int i = 0; i < axes && i < PORT_PAD_AXES; i++)
            info->axes |= 1u << i;
        info->buttons = SDL_JoystickNumButtons(pad.joystick);
        if (info->buttons > PORT_PAD_BUTTONS)
            info->buttons = PORT_PAD_BUTTONS;
        info->povs = SDL_JoystickNumHats(pad.joystick) > 0 ? 1 : 0;
    }
    return true;
}

static void ReadPadState(const Pad &pad, PortPadState *state)
{
    if (pad.controller) {
        SDL_GameController *c = pad.controller;
        state->axes[PORT_PAD_AXIS_X] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
        state->axes[PORT_PAD_AXIS_Y] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
        state->axes[PORT_PAD_AXIS_Z] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
        state->axes[PORT_PAD_AXIS_RZ] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY);
        for (int i = 0; i < NUM_CONTROLLER_BUTTONS; i++)
            if (controllerButtons[i] != SDL_CONTROLLER_BUTTON_INVALID &&
                SDL_GameControllerGetButton(c, controllerButtons[i]))
                state->buttons[i] = 0x80;
        if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > TRIGGER_PRESSED)
            state->buttons[4] = 0x80;
        if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > TRIGGER_PRESSED)
            state->buttons[5] = 0x80;
        return;
    }
    SDL_Joystick *j = pad.joystick;
    int axes = SDL_JoystickNumAxes(j);
    for (int i = 0; i < axes && i < PORT_PAD_AXES; i++)
        state->axes[i] = SDL_JoystickGetAxis(j, i);
    int buttons = SDL_JoystickNumButtons(j);
    for (int i = 0; i < buttons && i < PORT_PAD_BUTTONS; i++)
        if (SDL_JoystickGetButton(j, i))
            state->buttons[i] = 0x80;
    if (SDL_JoystickNumHats(j) > 0) {
        static const unsigned hatAngles[16] = {
            // SDL_HAT_ bits: up 1, right 2, down 4, left 8
            0xffffffffu, 0, 9000, 4500, 18000, 0xffffffffu, 13500, 0xffffffffu,
            27000, 31500, 0xffffffffu, 0xffffffffu, 22500, 0xffffffffu, 0xffffffffu, 0xffffffffu,
        };
        state->pov = hatAngles[SDL_JoystickGetHat(j, 0) & 15];
    }
}

bool PortPadGetState(int index, PortPadState *state)
{
    memset(state, 0, sizeof(*state));
    state->pov = 0xffffffffu;
    if (index < 0 || index >= (int)pads.size() || !SDL_JoystickGetAttached(pads[index].joystick))
        return false;
    ReadPadState(pads[index], state);
#if defined(__ANDROID__)
    // The touch overlay's virtual controller and a real controller are both the player's,
    // and the game reads pad 0: merge every other pad's sticks and buttons into it, so a
    // paired controller keeps working beside the on-screen pad.
    if (touchPad && index == 0) {
        for (size_t i = 1; i < pads.size(); i++) {
            if (!SDL_JoystickGetAttached(pads[i].joystick))
                continue;
            PortPadState other;
            memset(&other, 0, sizeof(other));
            other.pov = 0xffffffffu;
            ReadPadState(pads[i], &other);
            for (int axis = 0; axis < PORT_PAD_AXES; axis++)
                if (abs((int)other.axes[axis]) > abs((int)state->axes[axis]))
                    state->axes[axis] = other.axes[axis];
            for (int button = 0; button < PORT_PAD_BUTTONS; button++)
                if (other.buttons[button])
                    state->buttons[button] = 0x80;
            if (state->pov == 0xffffffffu)
                state->pov = other.pov;
        }
    }
#endif
    return true;
}

bool PortWindowIsShiftDown(bool right)
{
    const Uint8 *keys = SDL_GetKeyboardState(NULL);
    return keys[right ? SDL_SCANCODE_RSHIFT : SDL_SCANCODE_LSHIFT] != 0;
}

void PortWindowSwap(bool vsync)
{
    if (!context)
        return;
    // on the thread whose context is current (the render queue's): the flip's rwRASTERFLIPWAITVSYNC, which PC's
    // psCameraShowRaster passes with the frame limiter on (D3D9's _rwD3D9RasterShowRaster resets the device with
    // D3DPRESENT_INTERVAL_ONE for it). Adaptive where the driver has it (a late frame swaps at once rather than a whole
    // refresh later), else every refresh (#4654)
    static int vsyncSet = -1;
    if (vsyncSet != (vsync ? 1 : 0)) {
        vsyncSet = vsync ? 1 : 0;
        int interval = 0;
        if (vsync)
            interval = SDL_GL_SetSwapInterval(-1) == 0 ? -1 : 1;
        if (interval != -1 && SDL_GL_SetSwapInterval(interval) != 0)
            fprintf(stderr, "SDL2: swap interval %d: %s\n", interval, SDL_GetError());
        else if (getenv("GTASA_PORT_TRACE"))
            fprintf(stderr, "SDL2: swap interval %d\n", interval);
    }
    // the first swaps' errors (#4745): a surface that never shows (eglSwapBuffers failing on a window system its EGL
    // platform isn't) is a black window, said here once
    static int checkedSwaps;
    if (checkedSwaps < 3) {
        checkedSwaps++;
        SDL_ClearError();
        SDL_GL_SwapWindow(window);
        const char *error = SDL_GetError();
        static bool said;
        if (error && *error && !said) {
            said = true;
            fprintf(stderr, "renderer: the swap failed, the window may show nothing: %s (video driver %s; "
                    "gta_sa --diagnose)\n", error, SDL_GetCurrentVideoDriver());
        }
        return;
    }
#if defined(__ANDROID__)
    static unsigned long long sampleStart = 0, swapTotal = 0;
    static unsigned swapCount = 0;
    static unsigned long long cpuStart = 0;
    struct timespec cpu;
    unsigned long long begin = PortNanoseconds();
    if (!sampleStart) {
        sampleStart = begin;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0)
            cpuStart = (unsigned long long)cpu.tv_sec * 1000000000ull + cpu.tv_nsec;
    }
#endif
    PortWaitNote("the swap (SDL_GL_SwapWindow)");
    SDL_GL_SwapWindow(window);
    PortWaitNote(NULL);
#if defined(__ANDROID__)
    unsigned long long end = PortNanoseconds();
    swapTotal += end - begin;
    ++swapCount;
    if (end - sampleStart >= 1000000000ull) {
        unsigned long long cpuNow = 0;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0)
            cpuNow = (unsigned long long)cpu.tv_sec * 1000000000ull + cpu.tv_nsec;
        fprintf(stderr, "present: %.1f swaps/s, %.2f ms/swap, thread CPU %.1f%% (includes game and GL submission)\n",
                swapCount * 1e9 / (end - sampleStart), swapTotal / (1e6 * swapCount),
                cpuNow >= cpuStart ? 100.0 * (cpuNow - cpuStart) / (end - sampleStart) : 0.0);
        sampleStart = end;
        cpuStart = cpuNow;
        swapTotal = 0;
        swapCount = 0;
    }
#endif
}

bool PortWindowCreateGLContext()
{
    if (!window)
        return false;
    if (!context) {
        context = SDL_GL_CreateContext(window);
        if (!context) {
            fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError());
            return false;
        }
    }
    return true;
}

void PortWindowGLMakeCurrent(bool current)
{
    if (SDL_GL_MakeCurrent(window, current ? context : NULL) != 0)
        fprintf(stderr, "SDL_GL_MakeCurrent: %s\n", SDL_GetError());
}

void PortWindowGetDrawableSize(int *width, int *height)
{
    *width = *height = 0;
#if defined(GTASA_PORT_VULKAN)
    if (window && vulkanWindow) {
        SDL_Vulkan_GetDrawableSize(window, width, height);
        return;
    }
#endif
#if defined(__APPLE__)
    if (window && metalWindow) {
        SDL_Metal_GetDrawableSize(window, width, height);
        return;
    }
#endif
    if (window && plainWindow)
        SDL_GetWindowSizeInPixels(window, width, height);
    else if (window)
        SDL_GL_GetDrawableSize(window, width, height);
}

#if defined(GTASA_PORT_VULKAN)
bool PortWindowVulkanInstanceExtensions(unsigned *count, const char **names)
{
#if defined(__ANDROID__)
    if (!window || !count) return false;
    if (!names) { *count = 2; return true; }
    if (*count < 2) return false;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    *count = 2;
    return true;
#else
    return window && SDL_Vulkan_GetInstanceExtensions(window, count, names);
#endif
}

bool PortWindowCreateVulkanSurface(void *instance, void *surface)
{
#if defined(__ANDROID__)
    extern bool PortTurnipCreateSurface(void *, void *, void *);
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (window && SDL_GetWindowWMInfo(window, &wm) && wm.subsystem == SDL_SYSWM_ANDROID)
        return PortTurnipCreateSurface(instance, surface, wm.info.android.window);
    return false;
#else
    if (window && SDL_Vulkan_CreateSurface(window, (VkInstance)instance, (VkSurfaceKHR *)surface))
        return true;
    fprintf(stderr, "SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    return false;
#endif
}

const char *PortWindowVulkanDeviceExtension() { return NULL; }
const void *PortWindowVulkanSwapchainNext() { return NULL; }
#endif

void *PortWindowGLGetProcAddress(const char *name) { return SDL_GL_GetProcAddress(name); }

// $GTASA_PORT_RENDER_CHECK: the window and its GL ES 2.0 context, as the renderer makes them, one cleared frame, and
// out, before the data folder is looked for (no game files needed): the CI's check that the GL ES context starts
// (Mesa's llvmpipe on SDL's offscreen driver on Linux, .github/workflows/linux-port.yml). With $GTASA_RENDERER=vulkan,
// in a build with the Vulkan backend, the Vulkan renderer's (render_check_vulkan.cpp, #4718)
int PortWindowRenderCheck()
{
#if defined(GTASA_PORT_METAL)
    // macOS: Metal's (render_check_metal.mm), its only renderer
    return PortWindowMetalRenderCheck();
#endif
#if defined(GTASA_PORT_VULKAN)
    const char *renderer = getenv("GTASA_RENDERER");
    if (renderer && strcmp(renderer, "vulkan") == 0) {
        vulkanWindow = true;
        return PortWindowVulkanRenderCheck();
    }
#endif
    typedef const unsigned char *(*GetStringFunction)(unsigned);
    typedef void (*ClearColorFunction)(float, float, float, float);
    typedef void (*ClearFunction)(unsigned);
    typedef unsigned (*GetErrorFunction)();
    if (!PortWindowInitialise())
        return 1;
    int status = 1;
    if (PortWindowCreate("gtasa-pc render check", 640, 480, false) && PortWindowCreateGLContext()) {
        PortWindowGLMakeCurrent(true);
        GetStringFunction getString = (GetStringFunction)SDL_GL_GetProcAddress("glGetString");
        ClearColorFunction clearColor = (ClearColorFunction)SDL_GL_GetProcAddress("glClearColor");
        ClearFunction clear = (ClearFunction)SDL_GL_GetProcAddress("glClear");
        GetErrorFunction getError = (GetErrorFunction)SDL_GL_GetProcAddress("glGetError");
        if (getString && clearColor && clear && getError) {
            const unsigned names[] = {0x1f00, 0x1f01, 0x1f02, 0x8b8c};  // GL_VENDOR, _RENDERER, _VERSION, GLSL's
            const char *labels[] = {"vendor", "renderer", "version", "shading language"};
            for (int i = 0; i < 4; i++) {
                const unsigned char *text = getString(names[i]);
                fprintf(stderr, "render check: GL %s: %s\n", labels[i], text ? (const char *)text : "(none)");
            }
            clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            clear(0x4000 | 0x100 | 0x400);  // colour, depth, stencil
            PortWindowSwap(false);
            unsigned error = getError();
            int pointWidth, pointHeight, pixelWidth, pixelHeight;
            SDL_GetWindowSize(window, &pointWidth, &pointHeight);
            SDL_GL_GetDrawableSize(window, &pixelWidth, &pixelHeight);
            fprintf(stderr, "render check: window %dx%d, drawable %dx%d, GL error 0x%x, video driver %s\n", pointWidth,
                    pointHeight, pixelWidth, pixelHeight, error, SDL_GetCurrentVideoDriver());
            status = error == 0 && getString(0x1f02) ? 0 : 1;
        } else
            fprintf(stderr, "render check: no glGetString/glClear from the context\n");
        PortWindowGLMakeCurrent(false);
    }
    PortWindowDestroy();
    PortWindowShutdown();
    fprintf(stderr, "render check: %s\n", status == 0 ? "ok" : "failed");
    return status;
}

void PortWindowMessageBox(bool error, const char *title, const char *text)
{
    fprintf(stderr, "%s: %s: %s\n", error ? "error" : "warning", title ? title : "", text ? text : "");
    // tests on a virtual display: no box to wait on
    if (getenv("GTASA_PORT_NO_MESSAGE_BOX"))
        return;
    // the box waits for the user, which the hang watchdog doesn't count
    PortHangWaitForUser(true);
    SDL_ShowSimpleMessageBox(error ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_WARNING, title, text, window);
    PortHangWaitForUser(false);
}

bool PortWindowIsHeadless() { return false; }

int PortTakeTestModeRequest()
{
    int mode = testMode;
    testMode = -1;
    return mode;
}

bool PortTakeScreenshotRequest(char *path, unsigned size)
{
    pthread_mutex_lock(&screenshotLock);
    bool wanted = !screenshotPath.empty();
    if (wanted) {
        snprintf(path, size, "%s", screenshotPath.c_str());
        screenshotPath.clear();
    }
    pthread_mutex_unlock(&screenshotLock);
    return wanted;
}
