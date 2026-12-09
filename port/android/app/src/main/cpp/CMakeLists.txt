cmake_minimum_required(VERSION 3.22)

project(gtasa_android C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

get_filename_component(REPO_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../../../.. ABSOLUTE)
set(SDL2_DIR "${REPO_ROOT}/port/android/third_party/SDL2")
set(OPENAL_DIR "${REPO_ROOT}/port/android/third_party/openal")

if(NOT EXISTS "${SDL2_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "SDL2 not found at ${SDL2_DIR}. Run port/android/tools/fetch-sdl2.sh first.")
endif()

if(NOT EXISTS "${OPENAL_DIR}/lib/libopenal.a")
    message(FATAL_ERROR
        "OpenAL Soft not found at ${OPENAL_DIR}. Run port/android/tools/fetch-openal.sh first.")
endif()

# OpenAL Soft, built for arm64 by tools/fetch-openal.sh: the port's audio device
# (the game's DirectSound units on OpenAL, port/linux/audio/dsound_openal.cpp).
add_library(openal STATIC IMPORTED)
set_target_properties(openal PROPERTIES
    IMPORTED_LOCATION "${OPENAL_DIR}/lib/libopenal.a"
    INTERFACE_INCLUDE_DIRECTORIES "${OPENAL_DIR}/include")

# Ogg Vorbis, built from the vendored sources: the game's radio and cutscene
# streams (Audio/AEVorbisDecoder.cpp) are Ogg files, and the Android NDK has no
# libvorbisfile. Without a real decoder every stream fails to open, which makes
# the game wait forever for the intro's cutscene track (a freeze at the airport)
# and leaves the radio silent.
set(VORBIS_DIR "${REPO_ROOT}/thirdparty/libvorbis-1.3.7")
set(OGG_DIR "${REPO_ROOT}/thirdparty/libogg-1.3.6")
file(GLOB VORBIS_SOURCES "${VORBIS_DIR}/lib/*.c")
list(FILTER VORBIS_SOURCES EXCLUDE REGEX "/vorbisenc\\.c$")
add_library(gtasa_vorbis STATIC
    ${VORBIS_SOURCES}
    "${OGG_DIR}/src/bitwise.c"
    "${OGG_DIR}/src/framing.c")
target_include_directories(gtasa_vorbis PUBLIC
    "${VORBIS_DIR}/include"
    "${OGG_DIR}/include")
target_include_directories(gtasa_vorbis PRIVATE
    "${VORBIS_DIR}/lib"
    "${OGG_DIR}/src"
    "${REPO_ROOT}/port/android/include")
target_compile_options(gtasa_vorbis PRIVATE -w -O2)

# SDL2 itself, for Android: SDLActivity, JNI, GL ES context, input, audio.
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${SDL2_DIR}" "${CMAKE_BINARY_DIR}/SDL2" EXCLUDE_FROM_ALL)

# The game: src/, the Linux port's platform layer, RWMBR's GL ES 2 renderer.
# It defines GTASA_CORE_OBJECTS (object libraries) in this scope.
include(FetchContent)
FetchContent_Declare(adrenotools_src GIT_REPOSITORY https://github.com/bylaws/libadrenotools.git GIT_TAG 8fae8ce254dfc1344527e05301e43f37dea2df80 GIT_SUBMODULES_RECURSE TRUE)
FetchContent_MakeAvailable(adrenotools_src)
FetchContent_Declare(volk_src GIT_REPOSITORY https://github.com/zeux/volk.git GIT_TAG vulkan-sdk-1.3.280.0)
FetchContent_GetProperties(volk_src)
if(NOT volk_src_POPULATED)
    FetchContent_Populate(volk_src)
endif()
add_library(gtasa_volk STATIC "${volk_src_SOURCE_DIR}/volk.c")
target_include_directories(gtasa_volk PUBLIC "${volk_src_SOURCE_DIR}")
target_compile_definitions(gtasa_volk PUBLIC VK_USE_PLATFORM_ANDROID_KHR)
target_link_libraries(gtasa_volk PRIVATE dl)
# Use the NDK's shaderc sources, building an ARM64 static library for runtime GLSL compilation.
set(SHADERC_NDK_DIR "${ANDROID_NDK}/sources/third_party/shaderc")
if(NOT EXISTS "${SHADERC_NDK_DIR}/Android.mk")
    message(FATAL_ERROR "NDK shaderc sources missing: ${SHADERC_NDK_DIR}")
endif()
set(SHADERC_BUILD "${CMAKE_BINARY_DIR}/shaderc-ndk")
set(SHADERC_ARCHIVE "${SHADERC_BUILD}/obj/local/arm64-v8a/libshaderc_combined.a")
add_custom_command(OUTPUT "${SHADERC_ARCHIVE}"
    COMMAND "${ANDROID_NDK}/ndk-build" -C "${SHADERC_NDK_DIR}"
        NDK_PROJECT_PATH=null APP_BUILD_SCRIPT=${SHADERC_NDK_DIR}/Android.mk
        APP_STL=c++_static APP_ABI=arm64-v8a APP_PLATFORM=android-24
        NDK_OUT=${SHADERC_BUILD}/obj NDK_LIBS_OUT=${SHADERC_BUILD}/libs
        -j4 libshaderc_combined
    VERBATIM)
add_custom_target(gtasa_shaderc_build DEPENDS "${SHADERC_ARCHIVE}")
add_library(gtasa_shaderc STATIC IMPORTED)
set_target_properties(gtasa_shaderc PROPERTIES IMPORTED_LOCATION "${SHADERC_ARCHIVE}")
add_dependencies(gtasa_shaderc gtasa_shaderc_build)
# NDK releases place Shaderc headers under different source directories.
file(GLOB_RECURSE SHADERC_HEADERS LIST_DIRECTORIES false "${SHADERC_NDK_DIR}/*shaderc.h")
set(SHADERC_INCLUDE_DIR "")
foreach(header IN LISTS SHADERC_HEADERS)
    if(header MATCHES "/shaderc/shaderc\\.h$")
        get_filename_component(header_dir "${header}" DIRECTORY)
        get_filename_component(SHADERC_INCLUDE_DIR "${header_dir}" DIRECTORY)
        break()
    endif()
endforeach()
if(NOT SHADERC_INCLUDE_DIR)
    message(FATAL_ERROR "Cannot locate shaderc/shaderc.h in ${SHADERC_NDK_DIR}")
endif()
message(STATUS "Shaderc headers: ${SHADERC_INCLUDE_DIR}")
add_subdirectory("${REPO_ROOT}/port/android/game" "${CMAKE_BINARY_DIR}/game")

# libmain.so: SDL_main + every game object. android.app.lib_name is "main".
add_library(main SHARED main.c "${REPO_ROOT}/port/android/platform/turnip_surface.cpp" ${GTASA_CORE_OBJECTS})
set_target_properties(main PROPERTIES LINKER_LANGUAGE CXX)

target_compile_options(main PRIVATE -Wall -Wextra -O2)
target_include_directories(main PRIVATE "${SHADERC_INCLUDE_DIR}")

# c++_static and c++abi first: the NDK's static C++ runtime, linked into libmain.so itself
# so the APK needs no libc++_shared.so, and the game does not borrow the copies SDL2 may
# carry. SDL2::SDL2 after them.
target_link_libraries(main
    c++_static
    c++abi
    SDL2::SDL2
    openal
    gtasa_vorbis
    adrenotools
    gtasa_shaderc
    gtasa_volk
    OpenSLES
    android
    log
    EGL
    GLESv2
    vulkan
    m
    dl)

add_dependencies(main gtasa_rq_prefixed gtasa_shaderc_build main_hook hook_impl file_redirect_hook gsl_alloc_hook)
