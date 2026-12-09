// Start-up diagnostics (#4745): a line printed at every start, and `gta_sa --diagnose`'s full report, so that a start
// that shows a black window or ends at once on another computer can be explained from its output alone.
//
// The line (PortDiagnosticsPrintLine, from main once the renderer started or failed) says the build's architecture,
// SDL's version and video driver, the renderer that runs and what it runs on (GL's version, vendor and renderer, or
// Vulkan's device and driver), why another one didn't start, and the Vulkan loader's version.
//
// The report (PortDiagnose) probes on its own, without the game's files: the environment that steers the drivers, the
// GL, EGL and Vulkan libraries this build's architecture can load, libglvnd's EGL vendor files and the Vulkan loader's
// driver (ICD) files with whether each one's library loads here (a 64-bit driver doesn't load in the 32-bit build),
// Mesa's DRI drivers, the kernel's GPU drivers and /dev/dri, EGL's displays (default, X11, Wayland, surfaceless) with a
// GL ES 2.0 context on each, SDL's video drivers and GL paths (X11's GLX and EGL, Wayland), and the Vulkan loader's
// instance and devices, each with what the renderer needs (rq/vulkan/RQVKDevice.cpp's Open). Libraries are opened with
// dlopen, so the report works in a build without GL ES or Vulkan too.
#include "platform.h"

#include <dirent.h>
#include <dlfcn.h>
#if defined(__ANDROID__)
#include <adrenotools/driver.h>
#include <android/native_window.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <SDL_syswm.h>
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <string>
#include <vector>

#if defined(GTASA_PORT_SDL2)
#include <SDL.h>
#include <SDL_vulkan.h>
#endif

#if defined(__has_include)
#if __has_include(<vulkan/vulkan.h>)
#define DIAGNOSE_VULKAN_DEVICES 1
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#endif
#endif

// stubs/render_null.cpp: whether a render queue backend is linked in
bool PortRenderBackendLinked(const char *name);

namespace {

// ---- what the start found ----

char glText[1024];
char softwareRenderer[256];

const char *Architecture()
{
#if defined(__i386__)
    return "i386 (32-bit)";
#elif defined(__x86_64__)
    return "x86-64 (64-bit)";
#elif defined(__aarch64__)
    return "arm64 (64-bit)";
#else
    return sizeof(void *) == 4 ? "32-bit" : "64-bit";
#endif
}

#if defined(__APPLE__)
const char *const VULKAN_LIBRARY = "libvulkan.1.dylib";
#elif defined(__ANDROID__)
const char *const VULKAN_LIBRARY = "libvulkan.so";
#else
const char *const VULKAN_LIBRARY = "libvulkan.so.1";
#endif

std::string VersionText(uint32_t version)
{
    char text[32];
    snprintf(text, sizeof(text), "%u.%u.%u", version >> 22 & 0x7f, version >> 12 & 0x3ff, version & 0xfff);
    return text;
}

// the Vulkan loader's version (vkEnumerateInstanceVersion), or why there's none
std::string LoaderVersion()
{
    void *library = dlopen(VULKAN_LIBRARY, RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        const char *error = dlerror();
        return std::string("no loader (") + (error ? error : VULKAN_LIBRARY) + ")";
    }
    typedef int (*EnumerateVersion)(uint32_t *);
    EnumerateVersion enumerate = (EnumerateVersion)dlsym(library, "vkEnumerateInstanceVersion");
    uint32_t version = 1u << 22;  // 1.0, the loaders without the call
    if (enumerate)
        enumerate(&version);
    return "loader " + VersionText(version);
}

std::string RendererLabel(const char *backend)
{
    if (strcmp(backend, "gles2") == 0)
        return "OpenGL";
    if (strcmp(backend, "vulkan") == 0)
        return "Vulkan";
    return backend;
}

// ---- the report's helpers ----

void Section(const char *title) { printf("\n== %s ==\n", title); }

std::string ReadFile(const std::string &path)
{
    std::string text;
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return text;
    char buffer[4096];
    size_t length;
    while ((length = fread(buffer, 1, sizeof(buffer), file)) > 0 && text.size() < (1 << 20))
        text.append(buffer, length);
    fclose(file);
    return text;
}

// a JSON file's first string value of a key, as the loaders' manifests have them (no nesting of the same key)
std::string JsonString(const std::string &text, const char *key)
{
    std::string quoted = std::string("\"") + key + "\"";
    size_t at = text.find(quoted);
    if (at == std::string::npos)
        return "";
    at = text.find(':', at + quoted.size());
    if (at == std::string::npos)
        return "";
    at = text.find('"', at);
    if (at == std::string::npos)
        return "";
    std::string value;
    for (size_t i = at + 1; i < text.size() && text[i] != '"'; i++) {
        if (text[i] == '\\' && i + 1 < text.size())
            i++;
        value += text[i];
    }
    return value;
}

std::vector<std::string> Split(const char *list, char separator)
{
    std::vector<std::string> parts;
    std::string part;
    for (const char *c = list ? list : ""; ; c++) {
        if (*c == separator || !*c) {
            if (!part.empty())
                parts.push_back(part);
            part.clear();
            if (!*c)
                break;
        } else
            part += *c;
    }
    return parts;
}

bool IsDirectory(const std::string &path)
{
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool IsFile(const std::string &path)
{
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

// the files of a folder ending in suffix, sorted
std::vector<std::string> FilesIn(const std::string &folder, const char *suffix)
{
    std::vector<std::string> files;
    DIR *dir = opendir(folder.c_str());
    if (!dir)
        return files;
    size_t suffixLength = strlen(suffix);
    while (struct dirent *entry = readdir(dir)) {
        size_t length = strlen(entry->d_name);
        if (length >= suffixLength && strcmp(entry->d_name + length - suffixLength, suffix) == 0)
            files.push_back(folder + "/" + entry->d_name);
    }
    closedir(dir);
    for (size_t i = 1; i < files.size(); i++)
        for (size_t j = i; j > 0 && files[j] < files[j - 1]; j--)
            files[j].swap(files[j - 1]);
    return files;
}

// an ELF file's class: "32-bit", "64-bit", or "" if it isn't one
const char *ElfClass(const std::string &path)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return "";
    unsigned char header[5] = {0};
    size_t got = fread(header, 1, 5, file);
    fclose(file);
    if (got != 5 || header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' || header[3] != 'F')
        return "";
    return header[4] == 1 ? "32-bit" : header[4] == 2 ? "64-bit" : "";
}

// whether a library loads in this process (its architecture, its dependencies): "loads" or dlopen's error. Drivers'
// libraries are opened as their loaders open them, so their constructors run; nothing is called
std::string TryLoad(const std::string &name)
{
    void *library = dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (library) {
        dlclose(library);
        return "loads";
    }
    const char *error = dlerror();
    return std::string("doesn't load: ") + (error ? error : "?");
}

void PrintLibrary(const char *name)
{
    std::string result = TryLoad(name);
    printf("  %-24s %s\n", name, result.c_str());
}

void PrintEnv(const char *name)
{
    const char *value = getenv(name);
    if (!value)
        return;
    // the long lists (XDG_DATA_DIRS in a nix shell) cut short
    if (strlen(value) > 400)
        printf("  %s=%.400s...\n", name, value);
    else
        printf("  %s=%s\n", name, value);
}

// a loader manifest's library (relative to the manifest's folder when it names one with a slash)
std::string ManifestLibrary(const std::string &manifest, const std::string &library)
{
    if (library.empty() || library[0] == '/' || library.find('/') == std::string::npos)
        return library;
    size_t slash = manifest.rfind('/');
    return (slash == std::string::npos ? std::string(".") : manifest.substr(0, slash)) + "/" + library;
}

void PrintManifest(const std::string &path)
{
    std::string text = ReadFile(path);
    if (text.empty()) {
        printf("  %s: can't be read\n", path.c_str());
        return;
    }
    std::string library = JsonString(text, "library_path");
    std::string arch = JsonString(text, "library_arch");
    std::string api = JsonString(text, "api_version");
    std::string resolved = ManifestLibrary(path, library);
    std::string loads = library.empty() ? "no library_path" : TryLoad(resolved);
    const char *elf = resolved.find('/') != std::string::npos ? ElfClass(resolved) : "";
    printf("  %s\n    library %s%s%s%s%s%s%s: %s\n", path.c_str(), library.c_str(), elf[0] ? " (" : "", elf,
           elf[0] ? ")" : "", arch.empty() ? "" : ", library_arch ", arch.c_str(),
           api.empty() ? "" : (", api_version " + api).c_str(), loads.c_str());
}

// the manifests in a folder list (each a folder or a file), deduplicated
void PrintManifests(const std::vector<std::string> &places, std::vector<std::string> &seen, bool &any)
{
    for (size_t i = 0; i < places.size(); i++) {
        std::vector<std::string> files;
        if (IsDirectory(places[i]))
            files = FilesIn(places[i], ".json");
        else if (IsFile(places[i]))
            files.push_back(places[i]);
        else {
            printf("  %s: not there\n", places[i].c_str());
            continue;
        }
        for (size_t f = 0; f < files.size(); f++) {
            bool known = false;
            for (size_t s = 0; s < seen.size(); s++)
                known = known || seen[s] == files[f];
            if (known)
                continue;
            seen.push_back(files[f]);
            PrintManifest(files[f]);
            any = true;
        }
    }
}

std::string Home(const char *variable, const char *underHome)
{
    const char *value = getenv(variable);
    if (value && *value)
        return value;
    const char *home = getenv("HOME");
    return std::string(home ? home : "") + underHome;
}

std::vector<std::string> DirList(const char *variable, const char *fallback)
{
    const char *value = getenv(variable);
    return Split(value && *value ? value : fallback, ':');
}

// ---- EGL, through dlopen ----

typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int EGLint;
typedef unsigned EGLBoolean;
typedef unsigned EGLenum;

struct Egl
{
    void *library;
    EGLDisplay (*getDisplay)(void *);
    EGLDisplay (*getPlatformDisplay)(EGLenum, void *, const intptr_t *);
    EGLBoolean (*initialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*terminate)(EGLDisplay);
    const char *(*queryString)(EGLDisplay, EGLint);
    EGLBoolean (*chooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLBoolean (*bindAPI)(EGLenum);
    EGLContext (*createContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLBoolean (*destroyContext)(EGLDisplay, EGLContext);
    EGLSurface (*createPbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
    EGLBoolean (*destroySurface)(EGLDisplay, EGLSurface);
    EGLBoolean (*makeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLint (*getError)();
    void *(*getProcAddress)(const char *);
};

const EGLint EGL_NONE_ = 0x3038;

const char *EglError(EGLint error)
{
    static const char *const names[] = {
        "EGL_SUCCESS", "EGL_NOT_INITIALIZED", "EGL_BAD_ACCESS", "EGL_BAD_ALLOC", "EGL_BAD_ATTRIBUTE",
        "EGL_BAD_CONFIG", "EGL_BAD_CONTEXT", "EGL_BAD_CURRENT_SURFACE", "EGL_BAD_DISPLAY", "EGL_BAD_MATCH",
        "EGL_BAD_NATIVE_PIXMAP", "EGL_BAD_NATIVE_WINDOW", "EGL_BAD_PARAMETER", "EGL_BAD_SURFACE", "EGL_CONTEXT_LOST",
    };
    if (error >= 0x3000 && error <= 0x300e)
        return names[error - 0x3000];
    return "an EGL error";
}

bool LoadEgl(Egl &egl, std::string &why)
{
    memset(&egl, 0, sizeof(egl));
    egl.library = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!egl.library) {
        const char *error = dlerror();
        why = std::string("libEGL.so.1 doesn't load: ") + (error ? error : "?");
        return false;
    }
#define EGL_FUNCTION(field, name) *(void **)&egl.field = dlsym(egl.library, name)
    EGL_FUNCTION(getDisplay, "eglGetDisplay");
    EGL_FUNCTION(getPlatformDisplay, "eglGetPlatformDisplay");
    EGL_FUNCTION(initialize, "eglInitialize");
    EGL_FUNCTION(terminate, "eglTerminate");
    EGL_FUNCTION(queryString, "eglQueryString");
    EGL_FUNCTION(chooseConfig, "eglChooseConfig");
    EGL_FUNCTION(bindAPI, "eglBindAPI");
    EGL_FUNCTION(createContext, "eglCreateContext");
    EGL_FUNCTION(destroyContext, "eglDestroyContext");
    EGL_FUNCTION(createPbufferSurface, "eglCreatePbufferSurface");
    EGL_FUNCTION(destroySurface, "eglDestroySurface");
    EGL_FUNCTION(makeCurrent, "eglMakeCurrent");
    EGL_FUNCTION(getError, "eglGetError");
    EGL_FUNCTION(getProcAddress, "eglGetProcAddress");
#undef EGL_FUNCTION
    if (!egl.getDisplay || !egl.initialize || !egl.queryString || !egl.chooseConfig || !egl.createContext ||
        !egl.makeCurrent || !egl.getError || !egl.getProcAddress) {
        why = "libEGL.so.1 lacks EGL 1.4's functions";
        return false;
    }
    return true;
}

// GL ES's glGetString in the current context: EGL's, or libGLESv2's
typedef const unsigned char *(*GetStringFunction)(unsigned);

GetStringFunction GlGetString(Egl &egl)
{
    GetStringFunction getString = (GetStringFunction)egl.getProcAddress("glGetString");
    if (!getString) {
        void *gles = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (gles)
            getString = (GetStringFunction)dlsym(gles, "glGetString");
    }
    return getString;
}

// one EGL display: its version, vendor and client APIs, how many GL ES 2.0 configs with 24-bit depth and 8-bit stencil
// it has, and a GL ES 2.0 context on it (surfaceless, else on a pbuffer) with its strings; a summary for the verdict
std::string ProbeEglDisplay(Egl &egl, const char *label, EGLDisplay display)
{
    printf("  %s: ", label);
    if (!display) {
        EGLint error = egl.getError();
        printf("no display (%s)\n", EglError(error));
        return std::string("no display (") + EglError(error) + ")";
    }
    EGLint major = 0, minor = 0;
    if (!egl.initialize(display, &major, &minor)) {
        EGLint error = egl.getError();
        printf("eglInitialize failed (%s)\n", EglError(error));
        return std::string("eglInitialize failed (") + EglError(error) + ")";
    }
    const char *vendor = egl.queryString(display, 0x3053);      // EGL_VENDOR
    const char *version = egl.queryString(display, 0x3054);     // EGL_VERSION
    const char *apis = egl.queryString(display, 0x308d);        // EGL_CLIENT_APIS
    const char *extensions = egl.queryString(display, 0x3055);  // EGL_EXTENSIONS
    printf("EGL %d.%d, %s, %s, APIs %s\n", major, minor, vendor ? vendor : "?", version ? version : "?",
           apis ? apis : "?");
    std::string summary;
    // a config as the game's window asks SDL for: GL ES 2.0, 24-bit depth, 8-bit stencil (any surface type)
    const EGLint wanted[] = {0x3040, 4, 0x3025, 24, 0x3026, 8, 0x3033, 0, EGL_NONE_};
    EGLint numConfigs = 0;
    EGLConfig config = NULL;
    egl.chooseConfig(display, wanted, &config, 1, &numConfigs);
    EGLint total = 0;
    egl.chooseConfig(display, wanted, NULL, 0, &total);
    printf("    GL ES 2.0 configs with depth 24 and stencil 8: %d\n", total);
    if (!numConfigs) {
        egl.terminate(display);
        return "no GL ES 2.0 config with depth 24 and stencil 8";
    }
    bool surfaceless = extensions && strstr(extensions, "EGL_KHR_surfaceless_context");
    EGLSurface surface = NULL;
    if (!surfaceless) {
        const EGLint pbufferConfig[] = {0x3040, 4, 0x3025, 24, 0x3026, 8, 0x3033, 1, EGL_NONE_};
        numConfigs = 0;
        egl.chooseConfig(display, pbufferConfig, &config, 1, &numConfigs);
        const EGLint size[] = {0x3057, 16, 0x3056, 16, EGL_NONE_};
        if (numConfigs && egl.createPbufferSurface)
            surface = egl.createPbufferSurface(display, config, size);
    }
    if (egl.bindAPI)
        egl.bindAPI(0x30a0);  // EGL_OPENGL_ES_API
    const EGLint contextAttributes[] = {0x3098, 2, EGL_NONE_};  // EGL_CONTEXT_CLIENT_VERSION 2
    EGLContext context = egl.createContext(display, config, NULL, contextAttributes);
    if (!context) {
        EGLint error = egl.getError();
        printf("    GL ES 2.0 context: not made (%s)\n", EglError(error));
        summary = std::string("no GL ES 2.0 context (") + EglError(error) + ")";
    } else if (!surfaceless && !surface) {
        printf("    GL ES 2.0 context: made, but no pbuffer to make it current on\n");
        summary = "a context, untested (no pbuffer)";
    } else if (!egl.makeCurrent(display, surface, surface, context)) {
        EGLint error = egl.getError();
        printf("    GL ES 2.0 context: made, not current (%s)\n", EglError(error));
        summary = std::string("a context that can't be made current (") + EglError(error) + ")";
    } else {
        GetStringFunction getString = GlGetString(egl);
        const char *glVersion = getString ? (const char *)getString(0x1f02) : NULL;
        const char *glVendor = getString ? (const char *)getString(0x1f00) : NULL;
        const char *glRenderer = getString ? (const char *)getString(0x1f01) : NULL;
        printf("    GL ES 2.0 context: %s, %s, %s\n", glVersion ? glVersion : "(no GL_VERSION)",
               glVendor ? glVendor : "?", glRenderer ? glRenderer : "?");
        bool blit = glVersion && strncmp(glVersion, "OpenGL ES ", 10) == 0 && atoi(glVersion + 10) >= 3;
        bool software = glRenderer && (strstr(glRenderer, "llvmpipe") || strstr(glRenderer, "softpipe") ||
                                       strstr(glRenderer, "swrast"));
        printf("    GL ES 3.0 blit (the back buffer scaled to the window): %s%s\n", blit ? "yes" : "no",
               software ? "; software rendering (no GPU driver here)" : "");
        summary = std::string(glRenderer ? glRenderer : "?") + (software ? " (software)" : "");
        egl.makeCurrent(display, NULL, NULL, NULL);
    }
    if (context)
        egl.destroyContext(display, context);
    if (surface)
        egl.destroySurface(display, surface);
    egl.terminate(display);
    return summary;
}

void ReportEgl(std::vector<std::string> &verdicts)
{
    Section("EGL (GL ES 2.0, the OpenGL renderer's)");
    Egl egl;
    std::string why;
    if (!LoadEgl(egl, why)) {
        printf("  %s\n", why.c_str());
        verdicts.push_back("EGL: " + why);
        return;
    }
    const char *client = egl.queryString(NULL, 0x3055);  // EGL_EXTENSIONS of EGL_NO_DISPLAY: the client's
    printf("  client extensions: %s\n", client ? client : "(none: libglvnd found no vendor, or EGL 1.4)");
    std::string summary = ProbeEglDisplay(egl, "default display", egl.getDisplay(NULL));
    verdicts.push_back("EGL default display: " + summary);
    // the platforms by name, as SDL's X11 and Wayland drivers ask for them
    typedef EGLDisplay (*GetPlatformDisplayExt)(EGLenum, void *, const EGLint *);
    GetPlatformDisplayExt platformExt = (GetPlatformDisplayExt)egl.getProcAddress("eglGetPlatformDisplayEXT");
    if (!egl.getPlatformDisplay && !platformExt) {
        printf("  no eglGetPlatformDisplay: the platforms aren't probed one by one\n");
        return;
    }
    struct Platform
    {
        const char *label, *extension, *library, *connect, *disconnect;
        EGLenum platform;
    };
    const Platform platforms[] = {
        {"X11 display", "EGL_KHR_platform_x11", "libX11.so.6", "XOpenDisplay", "XCloseDisplay", 0x31d5},
        {"Wayland display", "EGL_KHR_platform_wayland", "libwayland-client.so.0", "wl_display_connect",
         "wl_display_disconnect", 0x31d8},
        {"surfaceless (Mesa, no window system)", "EGL_MESA_platform_surfaceless", NULL, NULL, NULL, 0x31dd},
    };
    for (size_t i = 0; i < sizeof(platforms) / sizeof(platforms[0]); i++) {
        const Platform &p = platforms[i];
        if (!client || !strstr(client, p.extension)) {
            printf("  %s: EGL has no %s\n", p.label, p.extension);
            if (p.platform == 0x31d5 && getenv("DISPLAY"))
                verdicts.push_back(std::string("EGL on X11: no ") + p.extension);
            continue;
        }
        void *native = NULL, *library = NULL;
        typedef void *(*Connect)(const char *);
        typedef int (*Disconnect)(void *);
        Disconnect disconnect = NULL;
        if (p.library) {
            const char *variable = p.platform == 0x31d5 ? "DISPLAY" : "WAYLAND_DISPLAY";
            if (!getenv(variable)) {
                printf("  %s: no $%s\n", p.label, variable);
                continue;
            }
            library = dlopen(p.library, RTLD_LAZY | RTLD_LOCAL);
            Connect connect = library ? (Connect)dlsym(library, p.connect) : NULL;
            disconnect = library ? (Disconnect)dlsym(library, p.disconnect) : NULL;
            native = connect ? connect(NULL) : NULL;
            if (!native) {
                printf("  %s: can't connect (%s)\n", p.label, library ? p.connect : dlerror());
                continue;
            }
        }
        EGLDisplay display;
        if (egl.getPlatformDisplay)
            display = egl.getPlatformDisplay(p.platform, native, NULL);
        else
            display = platformExt(p.platform, native, NULL);
        summary = ProbeEglDisplay(egl, p.label, display);
        verdicts.push_back(std::string("EGL ") + p.label + ": " + summary);
        if (native && disconnect)
            disconnect(native);
    }
}

// ---- the files and libraries the drivers come from ----

void ReportLibraries()
{
    Section("libraries (as this build loads them)");
    const char *const names[] = {
        "libEGL.so.1",       "libGLESv2.so.2",    "libGL.so.1",          "libGLX.so.0",       "libGLdispatch.so.0",
        "libEGL_mesa.so.0",  "libGLX_mesa.so.0",  "libEGL_nvidia.so.0",  "libGLX_nvidia.so.0", "libgbm.so.1",
        "libvulkan.so.1",    "libX11.so.6",       "libwayland-client.so.0",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        PrintLibrary(names[i]);
}

void ReportEglVendors()
{
    Section("libglvnd's EGL vendor files (which EGL driver libEGL.so.1 loads)");
    std::vector<std::string> places;
    if (getenv("__EGL_VENDOR_LIBRARY_FILENAMES")) {
        printf("  $__EGL_VENDOR_LIBRARY_FILENAMES: only these\n");
        places = Split(getenv("__EGL_VENDOR_LIBRARY_FILENAMES"), ':');
    } else {
        places = DirList("__EGL_VENDOR_LIBRARY_DIRS", "/etc/glvnd/egl_vendor.d:/usr/share/glvnd/egl_vendor.d");
        places.push_back("/run/opengl-driver/share/glvnd/egl_vendor.d");     // NixOS
        places.push_back("/run/opengl-driver-32/share/glvnd/egl_vendor.d");  // NixOS, 32-bit
    }
    std::vector<std::string> seen;
    bool any = false;
    PrintManifests(places, seen, any);
    if (!any)
        printf("  none: libEGL.so.1 has no driver to load (EGL_BAD_DISPLAY / EGL_NOT_INITIALIZED)\n");
}

void ReportDri()
{
    Section("Mesa's DRI and gallium drivers, the kernel's GPU drivers");
    std::vector<std::string> places = Split(getenv("LIBGL_DRIVERS_PATH"), ':');
    const char *const standard[] = {
        "/usr/lib/i386-linux-gnu/dri", "/usr/lib32/dri", "/usr/lib/dri", "/usr/lib64/dri",
        "/usr/lib/x86_64-linux-gnu/dri", "/usr/lib/aarch64-linux-gnu/dri", "/run/opengl-driver/lib/dri",
        "/run/opengl-driver-32/lib/dri",
    };
    for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); i++)
        places.push_back(standard[i]);
    for (size_t i = 0; i < places.size(); i++) {
        std::vector<std::string> drivers = FilesIn(places[i], ".so");
        if (drivers.empty())
            continue;
        std::string names;
        for (size_t d = 0; d < drivers.size() && d < 12; d++)
            names += (d ? ", " : "") + drivers[d].substr(drivers[d].rfind('/') + 1);
        if (drivers.size() > 12)
            names += ", ...";
        printf("  %s (%s): %s\n", places[i].c_str(), ElfClass(drivers[0]), names.c_str());
    }
    DIR *dir = opendir("/sys/class/drm");
    while (struct dirent *entry = dir ? readdir(dir) : NULL) {
        if (strncmp(entry->d_name, "card", 4) != 0 || strchr(entry->d_name, '-'))
            continue;
        char link[512], target[512];
        snprintf(link, sizeof(link), "/sys/class/drm/%s/device/driver", entry->d_name);
        ssize_t length = readlink(link, target, sizeof(target) - 1);
        target[length > 0 ? length : 0] = 0;
        const char *slash = strrchr(target, '/');
        std::string vendor = ReadFile(std::string("/sys/class/drm/") + entry->d_name + "/device/vendor");
        std::string device = ReadFile(std::string("/sys/class/drm/") + entry->d_name + "/device/device");
        vendor.erase(vendor.find_last_not_of("\n") + 1);
        device.erase(device.find_last_not_of("\n") + 1);
        printf("  %s: kernel driver %s, PCI %s:%s\n", entry->d_name, slash ? slash + 1 : "?", vendor.c_str(),
               device.c_str());
    }
    if (dir)
        closedir(dir);
    std::vector<std::string> nodes;
    DIR *dri = opendir("/dev/dri");
    while (struct dirent *entry = dri ? readdir(dri) : NULL) {
        if (entry->d_name[0] == '.')
            continue;
        std::string node = std::string("/dev/dri/") + entry->d_name;
        nodes.push_back(node + (access(node.c_str(), R_OK | W_OK) == 0 ? " (rw)" : " (no access)"));
    }
    if (dri)
        closedir(dri);
    std::string list;
    for (size_t i = 0; i < nodes.size(); i++)
        list += (i ? ", " : "") + nodes[i];
    printf("  /dev/dri: %s\n", nodes.empty() ? "nothing (no GPU device here, or a sandbox)" : list.c_str());
    if (access("/dev/nvidiactl", F_OK) == 0)
        printf("  /dev/nvidiactl: there (NVIDIA's driver)\n");
}

void ReportIcds()
{
    Section("the Vulkan loader's driver (ICD) files");
    std::vector<std::string> places;
    const char *only = getenv("VK_DRIVER_FILES")    ? "VK_DRIVER_FILES"
                       : getenv("VK_ICD_FILENAMES") ? "VK_ICD_FILENAMES"
                                                    : NULL;
    if (only) {
        printf("  $%s: only these\n", only);
        places = Split(getenv(only), ':');
    } else {
        places.push_back(Home("XDG_CONFIG_HOME", "/.config") + "/vulkan/icd.d");
        std::vector<std::string> config = DirList("XDG_CONFIG_DIRS", "/etc/xdg");
        for (size_t i = 0; i < config.size(); i++)
            places.push_back(config[i] + "/vulkan/icd.d");
        places.push_back("/etc/vulkan/icd.d");
        places.push_back(Home("XDG_DATA_HOME", "/.local/share") + "/vulkan/icd.d");
        std::vector<std::string> data = DirList("XDG_DATA_DIRS", "/usr/local/share:/usr/share");
        for (size_t i = 0; i < data.size(); i++)
            places.push_back(data[i] + "/vulkan/icd.d");
        places.push_back("/usr/share/vulkan/icd.d");
        places.push_back("/run/opengl-driver/share/vulkan/icd.d");     // NixOS
        places.push_back("/run/opengl-driver-32/share/vulkan/icd.d");  // NixOS, 32-bit
    }
    std::vector<std::string> added = Split(getenv("VK_ADD_DRIVER_FILES"), ':');
    for (size_t i = 0; i < added.size(); i++)
        places.push_back(added[i]);
    std::vector<std::string> existing;
    for (size_t i = 0; i < places.size(); i++)
        if (only || IsDirectory(places[i]) || IsFile(places[i]))
            existing.push_back(places[i]);
    std::vector<std::string> seen;
    bool any = false;
    PrintManifests(existing, seen, any);
    if (!any)
        printf("  none found: the loader has no driver (VK_ERROR_INCOMPATIBLE_DRIVER)\n");
    printf("  (a driver whose library doesn't load in this %s build is skipped by the loader)\n", Architecture());
}

#if defined(DIAGNOSE_VULKAN_DEVICES)
// the Vulkan loader's instance and devices, each with what the renderer needs, as RQVKDevice.cpp's Open checks it

#if defined(__ANDROID__)
static void Test19Present(PFN_vkGetInstanceProcAddr ip, VkInstance instance,
                          PFN_vkGetDeviceProcAddr dp, VkPhysicalDevice gpu,
                          VkDevice dev, uint32_t family, VkSurfaceKHR surface)
{
#define IFN(n) PFN_##n n = (PFN_##n)ip(instance, #n)
#define DFN(n) PFN_##n n = (PFN_##n)dp(dev, #n)
    IFN(vkGetPhysicalDeviceSurfaceSupportKHR);
    IFN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    IFN(vkGetPhysicalDeviceSurfaceFormatsKHR);
    DFN(vkCreateSwapchainKHR);
    DFN(vkDestroySwapchainKHR);
    DFN(vkGetSwapchainImagesKHR);
    DFN(vkAcquireNextImageKHR);
    DFN(vkGetDeviceQueue);
    DFN(vkCreateCommandPool);
    DFN(vkDestroyCommandPool);
    DFN(vkAllocateCommandBuffers);
    DFN(vkBeginCommandBuffer);
    DFN(vkEndCommandBuffer);
    DFN(vkCmdPipelineBarrier);
    DFN(vkCmdClearColorImage);
    DFN(vkCreateSemaphore);
    DFN(vkDestroySemaphore);
    DFN(vkQueueSubmit);
    DFN(vkQueuePresentKHR);
    DFN(vkDeviceWaitIdle);
#undef IFN
#undef DFN
    if (!vkGetPhysicalDeviceSurfaceSupportKHR || !vkGetPhysicalDeviceSurfaceCapabilitiesKHR ||
        !vkGetPhysicalDeviceSurfaceFormatsKHR || !vkCreateSwapchainKHR || !vkDestroySwapchainKHR ||
        !vkGetSwapchainImagesKHR || !vkAcquireNextImageKHR || !vkGetDeviceQueue ||
        !vkCreateCommandPool || !vkDestroyCommandPool || !vkAllocateCommandBuffers ||
        !vkBeginCommandBuffer || !vkEndCommandBuffer || !vkCmdPipelineBarrier || !vkCmdClearColorImage ||
        !vkCreateSemaphore || !vkDestroySemaphore || !vkQueueSubmit || !vkQueuePresentKHR || !vkDeviceWaitIdle) {
        fprintf(stderr, "turnip test19: missing Vulkan entry point\n");
        return;
    }
    VkSwapchainKHR chain = 0;
    VkCommandPool pool = 0;
    VkSemaphore acquired = 0, rendered = 0;
    VkQueue queue = NULL;
    vkGetDeviceQueue(dev, family, 0, &queue);
#define TRY(call) if ((result = (call)) != VK_SUCCESS) { fprintf(stderr, "turnip test19: %s = %d\n", #call, (int)result); break; }
    do {
        VkResult result;
        VkBool32 supported = VK_FALSE;
        TRY(vkGetPhysicalDeviceSurfaceSupportKHR(gpu, family, surface, &supported));
        if (!supported) { fprintf(stderr, "turnip test19: no present queue\n"); break; }
        VkSurfaceCapabilitiesKHR caps;
        TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            fprintf(stderr, "turnip test19: surface lacks transfer destination usage\n"); break;
        }
        uint32_t n = 0;
        TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, NULL));
        if (!n) break;
        std::vector<VkSurfaceFormatKHR> formats(n);
        TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, &formats[0]));
        VkSurfaceFormatKHR format = formats[0];
        if (format.format == VK_FORMAT_UNDEFINED) format.format = VK_FORMAT_R8G8B8A8_UNORM;
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) {
            extent.width = 640; extent.height = 480;
            if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
            if (extent.width > caps.maxImageExtent.width) extent.width = caps.maxImageExtent.width;
            if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
            if (extent.height > caps.maxImageExtent.height) extent.height = caps.maxImageExtent.height;
        }
        if (!extent.width || !extent.height) { fprintf(stderr, "turnip test19: zero extent\n"); break; }
        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (!(caps.supportedCompositeAlpha & alpha))
            alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & (~caps.supportedCompositeAlpha + 1u));
        VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface;
        ci.minImageCount = caps.minImageCount;
        ci.imageFormat = format.format;
        ci.imageColorSpace = format.colorSpace;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = alpha;
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci.clipped = VK_TRUE;
        TRY(vkCreateSwapchainKHR(dev, &ci, NULL, &chain));
        fprintf(stderr, "turnip test19: vkCreateSwapchainKHR = 0 (%ux%u)\n", extent.width, extent.height);
        n = 0;
        TRY(vkGetSwapchainImagesKHR(dev, chain, &n, NULL));
        if (!n) break;
        std::vector<VkImage> images(n);
        TRY(vkGetSwapchainImagesKHR(dev, chain, &n, &images[0]));
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        TRY(vkCreateSemaphore(dev, &si, NULL, &acquired));
        TRY(vkCreateSemaphore(dev, &si, NULL, &rendered));
        uint32_t index = 0;
        result = vkAcquireNextImageKHR(dev, chain, 2000000000ULL, acquired, 0, &index);
        fprintf(stderr, "turnip test19: vkAcquireNextImageKHR = %d\n", (int)result);
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) break;
        if (index >= n) break;
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = family;
        TRY(vkCreateCommandPool(dev, &pi, NULL, &pool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        VkCommandBuffer cmd = NULL;
        TRY(vkAllocateCommandBuffers(dev, &ai, &cmd));
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        TRY(vkBeginCommandBuffer(cmd, &bi));
        VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[index];
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &barrier);
        VkClearColorValue color;
        color.float32[0] = 0.05f; color.float32[1] = 0.8f; color.float32[2] = 0.2f; color.float32[3] = 1.0f;
        vkCmdClearColorImage(cmd, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &barrier.subresourceRange);
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 0, NULL, 1, &barrier);
        TRY(vkEndCommandBuffer(cmd));
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1; submit.pWaitSemaphores = &acquired; submit.pWaitDstStageMask = &stage;
        submit.commandBufferCount = 1; submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1; submit.pSignalSemaphores = &rendered;
        TRY(vkQueueSubmit(queue, 1, &submit, 0));
        fprintf(stderr, "turnip test19: vkQueueSubmit = 0\n");
        VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.waitSemaphoreCount = 1; present.pWaitSemaphores = &rendered;
        present.swapchainCount = 1; present.pSwapchains = &chain; present.pImageIndices = &index;
        result = vkQueuePresentKHR(queue, &present);
        fprintf(stderr, "turnip test19: vkQueuePresentKHR = %d\n", (int)result);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
            VkResult idle = vkDeviceWaitIdle(dev);
            fprintf(stderr, "turnip test19: device idle = %d\n", (int)idle);
            SDL_Delay(1500);
        }
    } while (false);
#undef TRY
    vkDeviceWaitIdle(dev);
    if (pool) vkDestroyCommandPool(dev, pool, NULL);
    if (rendered) vkDestroySemaphore(dev, rendered, NULL);
    if (acquired) vkDestroySemaphore(dev, acquired, NULL);
    if (chain) vkDestroySwapchainKHR(dev, chain, NULL);
}
#endif

void ReportVulkanDevices(std::vector<std::string> &verdicts, void *customLoader = NULL, void *probeWindow = NULL)
{
    Section("Vulkan (the Vulkan renderer's: 1.3, VK_KHR_swapchain, VK_KHR_push_descriptor, dynamic rendering)");
    void *library = customLoader ? customLoader : dlopen(VULKAN_LIBRARY, RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        const char *error = dlerror();
        printf("  %s doesn't load: %s\n", VULKAN_LIBRARY, error ? error : "?");
        verdicts.push_back(std::string("Vulkan: no loader (") + VULKAN_LIBRARY + ")");
        return;
    }
    PFN_vkGetInstanceProcAddr getProc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    if (!getProc) {
        printf("  %s has no vkGetInstanceProcAddr\n", VULKAN_LIBRARY);
        return;
    }
    PFN_vkEnumerateInstanceVersion enumerateVersion =
        (PFN_vkEnumerateInstanceVersion)getProc(NULL, "vkEnumerateInstanceVersion");
    uint32_t loader = VK_API_VERSION_1_0;
    if (enumerateVersion)
        enumerateVersion(&loader);
    printf("  loader: Vulkan %s\n", VersionText(loader).c_str());
    PFN_vkEnumerateInstanceExtensionProperties enumerateExtensions =
        (PFN_vkEnumerateInstanceExtensionProperties)getProc(NULL, "vkEnumerateInstanceExtensionProperties");
    if (enumerateExtensions) {
        uint32_t count = 0;
        enumerateExtensions(NULL, &count, NULL);
        std::vector<VkExtensionProperties> extensions(count);
        if (count)
            enumerateExtensions(NULL, &count, &extensions[0]);
        std::string names;
        for (uint32_t i = 0; i < count; i++)
            if (strstr(extensions[i].extensionName, "surface"))
                names += std::string(names.empty() ? "" : ", ") + extensions[i].extensionName;
        printf("  surface extensions: %s\n", names.empty() ? "none (no driver, or none with a window system)"
                                                             : names.c_str());
    }
    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)getProc(NULL, "vkCreateInstance");
    VkApplicationInfo application = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "gta_sa --diagnose";
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &application;
#if defined(__ANDROID__)
    const char *surfaceExtensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    if (customLoader) {
        info.enabledExtensionCount = 2;
        info.ppEnabledExtensionNames = surfaceExtensions;
    }
#endif
    VkInstance instance = NULL;
    VkResult result = createInstance ? createInstance(&info, NULL, &instance) : VK_ERROR_INITIALIZATION_FAILED;
    if (result != VK_SUCCESS) {
        printf("  vkCreateInstance: %d%s\n", (int)result,
               result == VK_ERROR_INCOMPATIBLE_DRIVER
                   ? " (VK_ERROR_INCOMPATIBLE_DRIVER: no driver of this build's architecture that loads, see the ICD "
                     "files above)"
                   : "");
        verdicts.push_back(result == VK_ERROR_INCOMPATIBLE_DRIVER ? "Vulkan: no driver (VK_ERROR_INCOMPATIBLE_DRIVER)"
                                                                  : "Vulkan: vkCreateInstance failed");
        return;
    }
#define INSTANCE_FUNCTION(type, name) type name = (type)getProc(instance, #name)
    INSTANCE_FUNCTION(PFN_vkDestroyInstance, vkDestroyInstance);
    INSTANCE_FUNCTION(PFN_vkEnumeratePhysicalDevices, vkEnumeratePhysicalDevices);
    INSTANCE_FUNCTION(PFN_vkGetPhysicalDeviceProperties, vkGetPhysicalDeviceProperties);
    INSTANCE_FUNCTION(PFN_vkGetPhysicalDeviceProperties2, vkGetPhysicalDeviceProperties2);
    INSTANCE_FUNCTION(PFN_vkGetPhysicalDeviceFeatures2, vkGetPhysicalDeviceFeatures2);
    INSTANCE_FUNCTION(PFN_vkEnumerateDeviceExtensionProperties, vkEnumerateDeviceExtensionProperties);
    INSTANCE_FUNCTION(PFN_vkGetPhysicalDeviceQueueFamilyProperties, vkGetPhysicalDeviceQueueFamilyProperties);
#undef INSTANCE_FUNCTION
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, NULL);
    std::vector<VkPhysicalDevice> devices(count);
    if (count)
        vkEnumeratePhysicalDevices(instance, &count, &devices[0]);
    if (!count) {
        printf("  no device\n");
        verdicts.push_back("Vulkan: the loader lists no device");
    }
#if defined(__ANDROID__)
    VkSurfaceKHR testSurface = 0;
    PFN_vkDestroySurfaceKHR destroySurface = NULL;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR surfaceSupport = NULL;
    if (customLoader) {
        SDL_Window *activeWindow = (SDL_Window *)probeWindow;
        // The render worker may own EGL; the Android window remains SDL's first window.
        if (!activeWindow) fprintf(stderr, "turnip test18: no dedicated Vulkan window\n");
        SDL_SysWMinfo wm;
        SDL_VERSION(&wm.version);
        PFN_vkCreateAndroidSurfaceKHR createSurface =
            (PFN_vkCreateAndroidSurfaceKHR)getProc(instance, "vkCreateAndroidSurfaceKHR");
        destroySurface = (PFN_vkDestroySurfaceKHR)getProc(instance, "vkDestroySurfaceKHR");
        surfaceSupport = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)getProc(instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (activeWindow && SDL_GetWindowWMInfo(activeWindow, &wm) &&
            wm.subsystem == SDL_SYSWM_ANDROID && wm.info.android.window && createSurface && destroySurface) {
            VkAndroidSurfaceCreateInfoKHR si = {VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
            si.window = wm.info.android.window;
            VkResult sr = createSurface(instance, &si, NULL, &testSurface);
            fprintf(stderr, "turnip test17: vkCreateAndroidSurfaceKHR = %d\n", (int)sr);
            if (sr != VK_SUCCESS) testSurface = 0;
        } else fprintf(stderr, "turnip test17: native window unavailable\n");
    }
#endif
    std::string usable;
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(devices[i], &properties);
        VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &driver;
        if (vkGetPhysicalDeviceProperties2 && properties.apiVersion >= VK_API_VERSION_1_2)
            vkGetPhysicalDeviceProperties2(devices[i], &properties2);
        const char *types[] = {"other", "integrated GPU", "discrete GPU", "virtual GPU", "CPU (software)"};
        printf("  device %u: %s, %s, Vulkan %s, driver %s %s\n", i, properties.deviceName,
               properties.deviceType <= VK_PHYSICAL_DEVICE_TYPE_CPU ? types[properties.deviceType] : "?",
               VersionText(properties.apiVersion).c_str(), driver.driverName[0] ? driver.driverName : "?",
               driver.driverInfo);
        uint32_t numExtensions = 0;
        vkEnumerateDeviceExtensionProperties(devices[i], NULL, &numExtensions, NULL);
        std::vector<VkExtensionProperties> extensions(numExtensions);
        if (numExtensions)
            vkEnumerateDeviceExtensionProperties(devices[i], NULL, &numExtensions, &extensions[0]);
        bool swapchain = false, push = false;
        for (uint32_t e = 0; e < numExtensions; e++) {
            swapchain = swapchain || strcmp(extensions[e].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
            push = push || strcmp(extensions[e].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0;
        }
        bool dynamicRendering = false;
        if (properties.apiVersion >= VK_API_VERSION_1_3 && vkGetPhysicalDeviceFeatures2) {
            VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features.pNext = &features13;
            vkGetPhysicalDeviceFeatures2(devices[i], &features);
            dynamicRendering = features13.dynamicRendering != VK_FALSE;
        }
        uint32_t numFamilies = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &numFamilies, NULL);
        std::vector<VkQueueFamilyProperties> families(numFamilies);
        if (numFamilies)
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &numFamilies, &families[0]);
#if defined(__ANDROID__)
        if (testSurface && surfaceSupport) {
            for (uint32_t q = 0; q < numFamilies; ++q) {
                VkBool32 present = VK_FALSE;
                VkResult sr = surfaceSupport(devices[i], q, testSurface, &present);
                fprintf(stderr, "turnip test17: queue %u present support = %u (result %d)\n", q, (unsigned)present, (int)sr);
            }
            PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR capsFn =
                (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)getProc(instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            if (capsFn) {
                VkSurfaceCapabilitiesKHR caps;
                VkResult sr = capsFn(devices[i], testSurface, &caps);
                fprintf(stderr, "turnip test17: surface capabilities = %d\n", (int)sr);
            }
        }
#endif
        // Test 16: exercise logical device creation using the custom loader,
        // without touching the OpenGL window or its context.
        if (customLoader && properties.apiVersion >= VK_API_VERSION_1_3 &&
            swapchain && push && dynamicRendering) {
            PFN_vkCreateDevice createDevice = (PFN_vkCreateDevice)getProc(instance, "vkCreateDevice");
            PFN_vkGetDeviceProcAddr getDeviceProc =
                (PFN_vkGetDeviceProcAddr)getProc(instance, "vkGetDeviceProcAddr");
            for (uint32_t q = 0; createDevice && getDeviceProc && q < numFamilies; ++q) {
                if (!(families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !families[q].queueCount)
                    continue;
                float priority = 1.0f;
                VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                queueInfo.queueFamilyIndex = q;
                queueInfo.queueCount = 1;
                queueInfo.pQueuePriorities = &priority;
                const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                                            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
                VkPhysicalDeviceVulkan13Features enabled = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
                enabled.dynamicRendering = VK_TRUE;
                VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
                deviceInfo.pNext = &enabled;
                deviceInfo.queueCreateInfoCount = 1;
                deviceInfo.pQueueCreateInfos = &queueInfo;
                deviceInfo.enabledExtensionCount = 2;
                deviceInfo.ppEnabledExtensionNames = extensions;
                VkDevice testDevice = NULL;
                VkResult status = createDevice(devices[i], &deviceInfo, NULL, &testDevice);
                fprintf(stderr, "turnip test16: vkCreateDevice = %d (queue %u)\n", (int)status, q);
                if (status == VK_SUCCESS) {
                    PFN_vkDestroyDevice destroy =
                        (PFN_vkDestroyDevice)getDeviceProc(testDevice, "vkDestroyDevice");
                    fprintf(stderr, "turnip test16: dynamic rendering command %s; push descriptors command %s\n",
                        getDeviceProc(testDevice, "vkCmdBeginRendering") ? "available" : "missing",
                        getDeviceProc(testDevice, "vkCmdPushDescriptorSetKHR") ? "available" : "missing");
#if defined(__ANDROID__)
                    if (testSurface && destroy) Test19Present(getProc, instance, getDeviceProc, devices[i], testDevice, q, testSurface);
#endif
                    if (destroy) destroy(testDevice, NULL);
                }
                break;
            }
        }
        bool graphics = false;
        for (uint32_t f = 0; f < numFamilies; f++)
            graphics = graphics || (families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT);
        std::string missing;
        if (properties.apiVersion < VK_API_VERSION_1_3)
            missing += ", Vulkan 1.3";
        if (!swapchain)
            missing += ", VK_KHR_swapchain";
        if (!push)
            missing += ", VK_KHR_push_descriptor";
        if (!dynamicRendering)
            missing += ", dynamic rendering";
        if (!graphics)
            missing += ", a graphics queue";
        printf("    the renderer's needs: %s\n",
               missing.empty() ? "all there (presenting to the window is checked at the start)"
                               : ("lacks " + missing.substr(2)).c_str());
        if (missing.empty() && usable.empty())
            usable = properties.deviceName;
    }
    if (count)
        verdicts.push_back(usable.empty() ? "Vulkan: no device has what the renderer needs" : "Vulkan: " + usable);
#if defined(__ANDROID__)
    if (testSurface && destroySurface) destroySurface(instance, testSurface, NULL);
#endif
    vkDestroyInstance(instance, NULL);
}
#endif

#if defined(GTASA_PORT_SDL2)
// one of SDL's GL paths, as the game's window takes it (window_sdl2.cpp): a hidden window, never shown
std::string ProbeSdlGl(bool depthStencil)
{
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, depthStencil ? 24 : 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, depthStencil ? 8 : 0);
    SDL_Window *window = SDL_CreateWindow("gta_sa --diagnose", 0, 0, 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_OPENGL);
    if (!window)
        return std::string("no window: ") + SDL_GetError();
    std::string result;
    SDL_GLContext context = SDL_GL_CreateContext(window);
    if (!context)
        result = std::string("no context: ") + SDL_GetError();
    else {
        GetStringFunction getString = (GetStringFunction)SDL_GL_GetProcAddress("glGetString");
        const char *version = getString ? (const char *)getString(0x1f02) : NULL;
        const char *renderer = getString ? (const char *)getString(0x1f01) : NULL;
        result = std::string(version ? version : "(no GL_VERSION)") + ", " + (renderer ? renderer : "?");
        SDL_GL_DeleteContext(context);
    }
    SDL_DestroyWindow(window);
    return result;
}

void ReportSdl(std::vector<std::string> &verdicts)
{
    Section("SDL (the window, and its GL and Vulkan paths)");
    SDL_version linked;
    SDL_GetVersion(&linked);
    printf("  SDL %d.%d.%d (built with %d.%d.%d)%s\n", linked.major, linked.minor, linked.patch, SDL_MAJOR_VERSION,
           SDL_MINOR_VERSION, SDL_PATCHLEVEL, linked.patch >= 50 ? ": sdl2-compat over SDL 3" : "");
    std::string compiled;
    for (int i = 0; i < SDL_GetNumVideoDrivers(); i++)
        compiled += std::string(i ? ", " : "") + SDL_GetVideoDriver(i);
    printf("  video drivers built in: %s\n", compiled.c_str());
    std::vector<std::string> drivers;
    const char *forced = getenv("SDL_VIDEODRIVER");
    if (forced && *forced)
        drivers = Split(forced, ',');
    else {
        if (getenv("WAYLAND_DISPLAY"))
            drivers.push_back("wayland");
        if (getenv("DISPLAY"))
            drivers.push_back("x11");
        if (drivers.empty())
            printf("  no $DISPLAY or $WAYLAND_DISPLAY: no window system to open a window on\n");
    }
    const char *egl = SDL_GetHint(SDL_HINT_VIDEO_X11_FORCE_EGL);
    std::string eglHint = egl ? egl : "";
    for (size_t i = 0; i < drivers.size(); i++) {
        const char *name = drivers[i].c_str();
        if (SDL_VideoInit(name) != 0) {
            printf("  %s: doesn't start (%s)\n", name, SDL_GetError());
            verdicts.push_back("SDL " + drivers[i] + ": doesn't start");
            continue;
        }
        int displays = SDL_GetNumVideoDisplays();
        SDL_DisplayMode desktop;
        if (displays > 0 && SDL_GetDesktopDisplayMode(0, &desktop) == 0)
            printf("  %s: %d display(s), the first %dx%d\n", name, displays, desktop.w, desktop.h);
        else
            printf("  %s: %d display(s)\n", name, displays);
        std::vector<std::string> paths;
        if (drivers[i] == "x11") {
            paths.push_back("0");
            paths.push_back("1");
        } else
            paths.push_back("");
        for (size_t p = 0; p < paths.size(); p++) {
            if (!paths[p].empty())
                SDL_SetHintWithPriority(SDL_HINT_VIDEO_X11_FORCE_EGL, paths[p].c_str(), SDL_HINT_OVERRIDE);
            const char *label = paths[p].empty()  ? "GL ES 2.0"
                                : paths[p] == "0" ? "GL ES 2.0 through GLX (SDL_VIDEO_X11_FORCE_EGL=0)"
                                                  : "GL ES 2.0 through EGL (SDL_VIDEO_X11_FORCE_EGL=1)";
            std::string result = ProbeSdlGl(true);
            printf("    %s, depth 24 stencil 8: %s\n", label, result.c_str());
            verdicts.push_back("SDL " + drivers[i] + (paths[p].empty() ? ": " : paths[p] == "0" ? " GLX: " : " EGL: ") +
                               result);
        }
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_X11_FORCE_EGL, eglHint.empty() ? "0" : eglHint.c_str(),
                                SDL_HINT_OVERRIDE);
        if (SDL_Vulkan_LoadLibrary(NULL) != 0)
            printf("    Vulkan: SDL can't use Vulkan (%s)\n", SDL_GetError());
        else {
            SDL_Window *window =
                SDL_CreateWindow("gta_sa --diagnose", 0, 0, 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN);
            unsigned count = 0;
            if (window && SDL_Vulkan_GetInstanceExtensions(window, &count, NULL)) {
                std::vector<const char *> names(count);
                SDL_Vulkan_GetInstanceExtensions(window, &count, count ? &names[0] : NULL);
                std::string list;
                for (unsigned e = 0; e < count; e++)
                    list += std::string(e ? ", " : "") + names[e];
                printf("    Vulkan: the window's surface needs %s\n", list.c_str());
            } else
                printf("    Vulkan: no window for Vulkan (%s)\n", SDL_GetError());
            if (window)
                SDL_DestroyWindow(window);
            SDL_Vulkan_UnloadLibrary();
        }
        SDL_VideoQuit();
    }
}
#endif

}  // namespace

void PortDiagnosticsSetGL(bool software, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(glText, sizeof(glText), format, args);
    va_end(args);
    softwareRenderer[0] = 0;
    if (software) {
        // the renderer's name: the third of "version, vendor, renderer"
        const char *renderer = strstr(glText, ", ");
        renderer = renderer ? strstr(renderer + 2, ", ") : NULL;
        snprintf(softwareRenderer, sizeof(softwareRenderer), "%s", renderer ? renderer + 2 : glText);
        char *end = strstr(softwareRenderer, ", ");
        if (end)
            *end = 0;
    }
}

const char *PortDiagnosticsSoftwareGL() { return softwareRenderer[0] ? softwareRenderer : NULL; }

void PortDiagnosticsPrintLine()
{
    std::string line = std::string("diagnostics: gta_sa ") + Architecture();
#if defined(GTASA_PORT_SDL2)
    SDL_version linked;
    SDL_GetVersion(&linked);
    const char *driver = SDL_GetCurrentVideoDriver();
    char sdl[96];
    snprintf(sdl, sizeof(sdl), ", SDL %d.%d.%d (%s)", linked.major, linked.minor, linked.patch,
             driver ? driver : "no video driver");
    line += sdl;
#else
    line += ", no window (headless)";
#endif
    const char *selected = PortRenderSelected();
    // the renderer's reason, or the window's (SDL couldn't make a window for it)
    const char *failure = PortRenderFailure()[0] ? PortRenderFailure() : PortWindowLastError();
    line += std::string(", renderer ") + RendererLabel(selected);
    bool vulkan = strcmp(selected, "vulkan") == 0;
    if (strcmp(selected, "gles2") == 0)
        line += std::string(": ") + (glText[0] ? glText : failure[0] ? failure : "not started");
    else if (vulkan) {
        const char *description = PortRenderDescription();
        line += std::string(": ") + (description[0] ? description : failure[0] ? "failed: " + std::string(failure)
                                                                                 : std::string("not started"));
    }
    if (!vulkan)
        line += "; Vulkan " + LoaderVersion() + ", not used";
    fprintf(stderr, "%s\n", line.c_str());
}

#if defined(__ANDROID__)
extern "C" int PortTurnipStandaloneProbe()
{
    fprintf(stderr, "turnip test18: dedicated Vulkan window, no EGL context\n");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "turnip test18: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *probeWindow = SDL_CreateWindow("Turnip probe", 0, 0, 640, 480, SDL_WINDOW_VULKAN);
    if (!probeWindow) {
        fprintf(stderr, "turnip test18: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
#if defined(DIAGNOSE_VULKAN_DEVICES)
        const char *user = getenv("GTASA_USER_DIR");
        Dl_info module;
        if (user && dladdr((void *)&PortDiagnosticsPrintLine, &module) && module.dli_fname) {
            std::string hooks(module.dli_fname);
            size_t slash = hooks.find_last_of('/');
            if (slash != std::string::npos) {
                hooks.resize(slash + 1);
                std::string dir = std::string(user) + "/turnip/";
                std::string driver = dir + "libvulkan_freedreno.so";
                if (access(driver.c_str(), R_OK) == 0) {
                    fprintf(stderr, "turnip probe: opening private driver\n");
                    void *custom = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL,
                        ADRENOTOOLS_DRIVER_CUSTOM, NULL, hooks.c_str(), dir.c_str(),
                        "libvulkan_freedreno.so", NULL, NULL);
                    if (custom) {
                        std::vector<std::string> customVerdicts;
                        ReportVulkanDevices(customVerdicts, custom, probeWindow);
                        for (size_t i = 0; i < customVerdicts.size(); ++i)
                            fprintf(stderr, "turnip probe: %s\n", customVerdicts[i].c_str());
                    } else fprintf(stderr, "turnip probe: custom loader failed\n");
                } else fprintf(stderr, "turnip probe: no private driver installed\n");
            }
        }
#else
    fprintf(stderr, "turnip test18: Vulkan headers unavailable\n");
#endif
    SDL_DestroyWindow(probeWindow);
    SDL_Quit();
    fprintf(stderr, "turnip test18: probe finished; normal launch uses OpenGL\n");
    return 0;
}
#endif

int PortDiagnose()
{
    std::vector<std::string> verdicts;
    printf("gta_sa --diagnose (paste all of it into the issue)\n");
    Section("build");
#if defined(__clang__)
    std::string compiler = "clang " __clang_version__;
#else
    std::string compiler = "a GNU compiler";
#endif
    compiler.erase(compiler.find_last_not_of(' ') + 1);
    printf("  %s, built with %s\n", Architecture(), compiler.c_str());
    std::string backends;
    const char *const names[] = {"gles2", "vulkan"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (PortRenderBackendLinked(names[i]))
            backends += (backends.empty() ? "" : ", ") + RendererLabel(names[i]);
    printf("  renderers: %s\n", backends.empty() ? "none (the null renderer)" : backends.c_str());
    struct utsname system;
    if (uname(&system) == 0)
        printf("  system: %s %s %s\n", system.sysname, system.release, system.machine);
    std::string release = ReadFile("/etc/os-release");
    std::string pretty = JsonString("{" + release + "}", "PRETTY_NAME");
    if (pretty.empty()) {
        size_t at = release.find("PRETTY_NAME=");
        if (at != std::string::npos)
            pretty = release.substr(at + 12, release.find('\n', at) - at - 12);
    }
    printf("  distribution: %s\n", pretty.empty() ? "?" : pretty.c_str());

    Section("environment");
    const char *const variables[] = {
        "XDG_SESSION_TYPE", "DISPLAY", "WAYLAND_DISPLAY", "SDL_VIDEODRIVER", "SDL_VIDEO_X11_FORCE_EGL",
        "SDL_VIDEO_FORCE_EGL", "LIBGL_ALWAYS_SOFTWARE", "LIBGL_DRIVERS_PATH", "MESA_LOADER_DRIVER_OVERRIDE",
        "GALLIUM_DRIVER", "__GLX_VENDOR_LIBRARY_NAME", "__EGL_VENDOR_LIBRARY_FILENAMES", "__EGL_VENDOR_LIBRARY_DIRS",
        "EGL_PLATFORM", "VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES", "VK_LOADER_DEBUG",
        "VK_INSTANCE_LAYERS", "LD_LIBRARY_PATH", "LD_PRELOAD", "GTASA_RENDERER", "GTASA_PORT_VULKAN_DEVICE",
        "GTASA_PORT_VULKAN_TEST_MASK", "XDG_DATA_DIRS",
    };
    for (size_t i = 0; i < sizeof(variables) / sizeof(variables[0]); i++)
        PrintEnv(variables[i]);
    char settings[64] = "";
    if (PortSettingsGetString("GTA:San Andreas", "Renderer", settings, sizeof(settings)))
        printf("  settings.ini's renderer: %s\n", settings);
    char note[256] = "";
    if (PortSettingsGetString("GTA:San Andreas", "RendererNote", note, sizeof(note)) && note[0])
        printf("  the last start's note: %s\n", note);

    ReportLibraries();
    ReportEglVendors();
    ReportDri();
    ReportEgl(verdicts);
#if defined(GTASA_PORT_SDL2)
    ReportSdl(verdicts);
#endif
    ReportIcds();
#if defined(DIAGNOSE_VULKAN_DEVICES)
    ReportVulkanDevices(verdicts);
#else
    Section("Vulkan");
    printf("  %s (this build has no Vulkan headers: no device probe)\n", LoaderVersion().c_str());
#endif
    Section("summary");
    for (size_t i = 0; i < verdicts.size(); i++)
        printf("  %s\n", verdicts[i].c_str());
    printf("\nThe troubleshooting section of docs/linux-port.md says what to install for each failure.\n");
    fflush(stdout);
#if defined(GTASA_PORT_SDL2)
    SDL_Quit();
#endif
    return 0;
}
