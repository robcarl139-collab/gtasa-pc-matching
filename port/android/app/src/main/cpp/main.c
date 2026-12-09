/*
 * The Android entry point.
 *
 * SDLActivity loads libSDL2.so and libmain.so and calls SDL_main (SDL.h renames
 * main() to it). This sets up the folders the game expects, redirects the
 * game's stdout/stderr to logcat, and runs the Linux port's entry point
 * (port/linux/platform/osw_linux.cpp, gtasa_main).
 *
 * The game files are the player's own: /storage/emulated/0/GTA-SA must hold
 * models/, data/, audio/ ... (models/gta3.img and data/gta.dat are checked by
 * PortSelectDataDirectory). Nothing of the game ships in the APK.
 */

#include <SDL.h>
#include <shaderc/shaderc.h>

#include <android/log.h>
#include <jni.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "gtasa-android"

/* Bumped with build.gradle's versionName: the launcher shows the same string, so a
 * report can tell a new build from an old one at a glance. */
#ifndef PORT_VERSION
#define PORT_VERSION "1.0.3"
#endif

/* The folder the player copies the PC game into (GateActivity checks it too). */
#define GAME_DIR "/storage/emulated/0/GTA-SA"

extern int gtasa_main(int argc, char **argv);
extern int PortTurnipStandaloneProbe(void);

/* The touch overlay's virtual game controller (platform/window_sdl2.cpp). The pad is
 * attached when the window starts; these two calls move its sticks and press its
 * buttons, so the game runs in its console mode without a physical controller. */
extern void PortVirtualPadAxis(int axis, int value);
extern void PortVirtualPadButton(int button, int down);

/* Mission retry/skip (platform/mission_tools.cpp). The failure dialog calls these. */
extern void PortMissionRetry(void);
extern void PortMissionSkip(void);
extern void PortMissionDismissPrompt(void);

JNIEXPORT void JNICALL Java_mu_alma_gtasa_port_GameActivity_nativeMissionRetry(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    PortMissionRetry();
}

JNIEXPORT void JNICALL Java_mu_alma_gtasa_port_GameActivity_nativeMissionSkip(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    PortMissionSkip();
}

JNIEXPORT void JNICALL Java_mu_alma_gtasa_port_GameActivity_nativeMissionDismiss(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    PortMissionDismissPrompt();
}

JNIEXPORT void JNICALL Java_mu_alma_gtasa_port_TouchControlsView_nativePadAxis(JNIEnv *env, jclass clazz, jint axis,
                                                                               jint value)
{
    (void)env;
    (void)clazz;
    PortVirtualPadAxis((int)axis, (int)value);
}

JNIEXPORT void JNICALL Java_mu_alma_gtasa_port_TouchControlsView_nativePadButton(JNIEnv *env, jclass clazz, jint button,
                                                                                 jboolean down)
{
    (void)env;
    (void)clazz;
    PortVirtualPadButton((int)button, down ? 1 : 0);
}

/* ---- the game's stdout/stderr into logcat and a file --------------------- */

/* The same output, in the player's game folder: the launcher's Copy log action
 * reads it, so a freeze or a silent game can be diagnosed without adb. */
static FILE *port_log;

static void port_log_open(const char *dir)
{
    char path[1024];
    time_t now;
    struct tm when;
    char stamp[64];

    if (port_log)
        return;
    snprintf(path, sizeof(path), "%s/port.log", dir);
    port_log = fopen(path, "a");
    if (!port_log)
        return;  /* no storage access, or a folder that is not there: logcat only */
    now = time(NULL);
    localtime_r(&now, &when);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &when);
    fprintf(port_log, "\n==== GTA SA Port %s, %s ====\n", PORT_VERSION, stamp);
    fprintf(port_log, "game folder: %s\n", dir);
    fflush(port_log);
}

static void *logcat_reader(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buffer[1024];

    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer) - 1);
        if (n <= 0)
            break;
        buffer[n] = 0;
        __android_log_write(ANDROID_LOG_INFO, LOG_TAG, buffer);
        if (port_log) {
            fwrite(buffer, 1, (size_t)n, port_log);
            fflush(port_log);
        }
    }
    return NULL;
}

static void logcat_start(void)
{
    int fds[2];
    pthread_t thread;

    if (pipe(fds) != 0)
        return;
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (pthread_create(&thread, NULL, logcat_reader, (void *)(intptr_t)fds[0]) == 0)
        pthread_detach(thread);
}

/* ---- the folders --------------------------------------------------------- */

static int game_files_at(const char *dir)
{
    char path[1024];

    snprintf(path, sizeof(path), "%s/models/gta3.img", dir);
    if (access(path, R_OK) != 0)
        return 0;
    snprintf(path, sizeof(path), "%s/data/gta.dat", dir);
    return access(path, R_OK) == 0;
}

/* The launcher's settings (GateActivity writes launcher.conf into the app's files
 * folder): the game folder, the video mode and fullscreen. The native port reads
 * these as the environment variables it already knows. */
static void read_launcher_conf(const char *internal, char *game_dir, size_t game_size)
{
    char path[1024];
    char line[2048];
    FILE *file;

    /* the process outlives the game (SDL unloads libmain.so, then starts it again for
     * the next session), so a setting the launcher no longer wants must not linger */
    unsetenv("GTASA_PORT_VIDEOMODE");
    unsetenv("GTASA_PORT_WINDOWED");
    unsetenv("GTASA_RENDERER");
    unsetenv("GTASA_PORT_AUDIO");

    snprintf(path, sizeof(path), "%s/launcher.conf", internal);
    file = fopen(path, "r");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        char *newline = strchr(line, '\n');
        char *equals;
        char *key;
        char *value;
        size_t length;

        if (newline)
            *newline = 0;
        equals = strchr(line, '=');
        if (!equals)
            continue;
        *equals = 0;
        key = line;
        value = equals + 1;
        length = strlen(value);
        while (length > 0 && (value[length - 1] == '\r' || value[length - 1] == ' '))
            value[--length] = 0;

        if (!strcmp(key, "datadir") && *value)
            snprintf(game_dir, game_size, "%s", value);
        else if (!strcmp(key, "resolution") && *value)
            setenv("GTASA_PORT_VIDEOMODE", value, 1);
        else if (!strcmp(key, "fullscreen") && strcmp(value, "0") == 0)
            setenv("GTASA_PORT_WINDOWED", "1", 1);
        else if (!strcmp(key, "renderer") && *value)
            setenv("GTASA_RENDERER", value, 1);
        else if (!strcmp(key, "audio") && !strcmp(value, "off"))
            setenv("GTASA_PORT_AUDIO", "off", 1);
    }
    fclose(file);
}

int main(int argc, char **argv)
{
    static char game[1024];
    static char fallback[1024];
    static char user[1024];
    const char *dir;
    const char *external, *internal;
    char *args[2];
    int result;

    (void)argc;
    (void)argv;

    port_log_open(GAME_DIR);
    logcat_start();
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "GTA SA Port %s", PORT_VERSION);

    /* the launcher's settings, then the folders the game expects */
    internal = SDL_AndroidGetInternalStoragePath();
    game[0] = 0;
    if (internal) {
        read_launcher_conf(internal, game, sizeof(game));
        snprintf(user, sizeof(user), "%s/user", internal);
    } else {
        snprintf(user, sizeof(user), "/data/data/mu.alma.gtasa.port/files/user");
    }
    mkdir(user, 0770);

    dir = game[0] ? game : GAME_DIR;
    port_log_open(dir);  /* when the player keeps the game somewhere else */

    /* the player's folder, else the app's own external/internal folders (kept apart from
     * the launcher's path, which a fallback must not overwrite) */
    if (!game_files_at(dir)) {
        external = SDL_AndroidGetExternalStoragePath();
        if (external) {
            snprintf(fallback, sizeof(fallback), "%s/game", external);
            if (game_files_at(fallback)) {
                dir = fallback;
                __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "no game files at %s, using %s", game[0] ? game : GAME_DIR,
                                    dir);
            }
        }
    }
    if (!game_files_at(dir)) {
        internal = SDL_AndroidGetInternalStoragePath();
        if (internal) {
            snprintf(fallback, sizeof(fallback), "%s/game", internal);
            if (game_files_at(fallback)) {
                dir = fallback;
                __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "no game files at %s, using %s", game[0] ? game : GAME_DIR,
                                    dir);
            }
        }
    }

    /* Android launcher already selects renderer and resolution. */
    setenv("GTASA_PORT_SELECT", "skip", 1);
    setenv("GTASA_DATA", dir, 1);
    setenv("GTASA_USER_DIR", user, 1);

    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "game data %s", dir);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "user files %s", user);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "video mode %s%s",
                        getenv("GTASA_PORT_VIDEOMODE") ? getenv("GTASA_PORT_VIDEOMODE") : "native",
                        getenv("GTASA_PORT_WINDOWED") ? " (windowed)" : " (fullscreen)");
    fprintf(stderr, "GTA SA Port %s, audio %s\n", PORT_VERSION,
            getenv("GTASA_PORT_AUDIO") ? getenv("GTASA_PORT_AUDIO") : "on");

    if (chdir(dir) != 0)
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "chdir %s failed", dir);

    /* the game reads argc/argv for --data and friends; the folders are set above */
    args[0] = (char *)"gta_sa";
    args[1] = NULL;
    char marker[1200];
    snprintf(marker, sizeof(marker), "%s/turnip/probe_once", user);
    if (unlink(marker) == 0) {
        const char *source = "#version 450\nvoid main(){gl_Position=vec4(0.0,0.0,0.0,1.0);}\n";
        shaderc_compiler_t compiler = shaderc_compiler_initialize();
        shaderc_compile_options_t options = shaderc_compile_options_initialize();
        if (compiler && options) {
            shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
            shaderc_compilation_result_t spv = shaderc_compile_into_spv(compiler, source, strlen(source),
                shaderc_vertex_shader, "test21.vert", "main", options);
            if (spv) {
                fprintf(stderr, "shaderc test21: status=%d bytes=%zu message=%s\n",
                    (int)shaderc_result_get_compilation_status(spv), shaderc_result_get_length(spv),
                    shaderc_result_get_error_message(spv));
                shaderc_result_release(spv);
            } else fprintf(stderr, "shaderc test21: no result\n");
        } else fprintf(stderr, "shaderc test21: initialization failed\n");
        if (options) shaderc_compile_options_release(options);
        if (compiler) shaderc_compiler_release(compiler);
        result = PortTurnipStandaloneProbe();
    }
    else
        result = gtasa_main(1, args);

    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "gtasa_main returned %d", result);
    return result;
}
