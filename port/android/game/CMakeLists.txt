# The game itself, for Android: the Linux port's sources (src/, port/linux/platform,
# port/linux/renderer) compiled for arm64 against the NDK's GL ES 2 and SDL2.
#
# It is the same code the Linux port builds, with the same switches (PLATFORM_LINUX,
# GTA_PORT) and the same platform units replaced. What differs is the backend choice:
# OpenAL Soft's OpenSL ES output (port/linux/audio/dsound_openal.cpp), no user-track
# decoders, no movies, and the render queue's GL ES 2 backend linked as the only one
# (RQ_SINGLE_BACKEND), so no symbol prefixing step is needed. The launcher
# (app/src/main/cpp/main.c) calls gtasa_main().
#
# Expected to be added by the app's CMakeLists after SDL2::SDL2 exists.

get_filename_component(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../.. ABSOLUTE)
set(PORT_LINUX ${REPO_ROOT}/port/linux)

if(NOT DEFINED GTASA_RW_INCLUDE)
    set(GTASA_RW_INCLUDE
        ${REPO_ROOT}/port/android/third_party/rw36/Graphics/rwsdk/include/d3d9)
endif()
if(NOT EXISTS ${GTASA_RW_INCLUDE}/rwcore.h)
    message(FATAL_ERROR
        "RenderWare 3.6 headers not found at ${GTASA_RW_INCLUDE}. "
        "Run port/android/tools/fetch-rw36.sh first.")
endif()

include(${PORT_LINUX}/platform-units.cmake)

# PC's audio device units are compiled as they are on OpenAL (audio/dsound_openal.cpp),
# so they stay out of the replaced-units list.
list(REMOVE_ITEM GTASA_PLATFORM_UNITS ${GTASA_AUDIO_DEVICE_UNITS})

# ---- sources -------------------------------------------------------------

file(GLOB_RECURSE GAME_SOURCES CONFIGURE_DEPENDS
     ${REPO_ROOT}/src/Game/*.cpp ${REPO_ROOT}/src/Game/*.c)
file(GLOB_RECURSE RW_SOURCES CONFIGURE_DEPENDS
     ${REPO_ROOT}/src/RenderWare/*.c)

set(PLATFORM_UNITS_ABS)
foreach(unit ${GTASA_PLATFORM_UNITS})
    list(APPEND PLATFORM_UNITS_ABS ${REPO_ROOT}/${unit})
endforeach()
list(REMOVE_ITEM GAME_SOURCES ${PLATFORM_UNITS_ABS})
list(REMOVE_ITEM RW_SOURCES ${PLATFORM_UNITS_ABS})

# the game's third-party libraries, prepared by the Linux port's script
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(THIRDPARTY_OUT ${CMAKE_CURRENT_BINARY_DIR}/thirdparty)
execute_process(COMMAND ${Python3_EXECUTABLE} ${PORT_LINUX}/tools/thirdparty.py ${THIRDPARTY_OUT}
                RESULT_VARIABLE thirdparty_result)
if(NOT thirdparty_result EQUAL 0)
    message(FATAL_ERROR "tools/thirdparty.py failed (${thirdparty_result})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${PORT_LINUX}/tools/thirdparty.py ${PORT_LINUX}/thirdparty/pngrwreal.h)

file(GLOB JPEG_SOURCES ${THIRDPARTY_OUT}/jpeg-6b/j*.c)
list(FILTER JPEG_SOURCES EXCLUDE REGEX "/(jmemansi|jmemdos|jmemmac|jmemname)\\.c$")
file(GLOB ZLIB_SOURCES ${THIRDPARTY_OUT}/zlib-1.1.3/*.c)
file(GLOB PNG_SOURCES ${THIRDPARTY_OUT}/libpng-1.0.12/png*.c)

# ---- the port's compiler dialect -----------------------------------------

add_library(gtasa_port_flags INTERFACE)
target_compile_definitions(gtasa_port_flags INTERFACE
    PLATFORM_LINUX GTA_PORT NONMATCHING NOASM GTA_FIXES)
target_compile_options(gtasa_port_flags INTERFACE
    -O2
    -fno-strict-aliasing
    -fsigned-char
    -ffp-contract=off
    "SHELL:-isystem ${PORT_LINUX}/include"
    "SHELL:-include ${PORT_LINUX}/include/gtasa_linux_compat.h"
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++98 -fno-exceptions -fno-rtti>
    $<$<COMPILE_LANGUAGE:C>:-std=gnu99>
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-narrowing>
    $<$<COMPILE_LANGUAGE:CXX>:-fdelayed-template-parsing -fno-strict-return>
    -Wno-format-security)
target_include_directories(gtasa_port_flags INTERFACE ${REPO_ROOT}/src)
target_include_directories(gtasa_port_flags SYSTEM INTERFACE ${GTASA_RW_INCLUDE})
# Vorbis's headers (the game's AEVorbisDecoder.cpp). The decoder itself is the
# vendored libogg/libvorbis, built by app/src/main/cpp/CMakeLists.txt: with the
# real library the radio and the cutscene streams open, so the game does not
# wait forever for the intro's cutscene track.
target_include_directories(gtasa_port_flags INTERFACE
    ${REPO_ROOT}/thirdparty/libvorbis-1.3.7/include
    ${REPO_ROOT}/thirdparty/libogg-1.3.6/include
    ${REPO_ROOT}/port/android/include)

function(gtasa_quote_folders)
    foreach(source ${ARGN})
        get_filename_component(folder ${source} DIRECTORY)
        set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS "-iquote${folder}")
    endforeach()
endfunction()
gtasa_quote_folders(${GAME_SOURCES} ${RW_SOURCES})

# the game's C++ is char-unsigned (build.py's /J) and gets the precompiled header
set(GAME_CXX_OPTIONS -funsigned-char -include ${REPO_ROOT}/src/Game/precompiled.h)
foreach(source ${GAME_SOURCES})
    if(source MATCHES "/src/Game/")
        if(source MATCHES "\\.cpp$")
            set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS ${GAME_CXX_OPTIONS})
        else()
            set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS -funsigned-char)
        endif()
    endif()
endforeach()

add_library(gtasa_game OBJECT ${GAME_SOURCES})
target_link_libraries(gtasa_game PRIVATE gtasa_port_flags)

add_library(gtasa_renderware OBJECT ${RW_SOURCES})
target_link_libraries(gtasa_renderware PRIVATE gtasa_port_flags)

# ---- third-party ---------------------------------------------------------

set_source_files_properties(${JPEG_SOURCES} PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-funsigned-char")
add_library(gtasa_thirdparty OBJECT ${JPEG_SOURCES} ${ZLIB_SOURCES} ${PNG_SOURCES})
target_link_libraries(gtasa_thirdparty PRIVATE gtasa_port_flags)
target_include_directories(gtasa_thirdparty PRIVATE ${THIRDPARTY_OUT}/zlib-1.1.3)
target_compile_definitions(gtasa_thirdparty PRIVATE
    PNG_USER_MEM_SUPPORTED PNG_NO_STDIO PNG_NO_PROGRESSIVE_READ PNG_NO_WRITE_tIME)
target_compile_options(gtasa_thirdparty PRIVATE -w)
target_compile_definitions(gtasa_game PRIVATE GTASA_PORT_IJG_JPEGLIB)
target_include_directories(gtasa_game BEFORE PRIVATE ${THIRDPARTY_OUT}/jpeg-6b)

# ---- the renderer: RWMBR's GL ES 2 backend, linked as the only one -------

set(RENDERER_DIR ${PORT_LINUX}/renderer)
set(RQ_DIR ${RENDERER_DIR}/RWMBR/SDK/rq)

file(GLOB RQ_GLES2_SOURCES ${RQ_DIR}/es2/*.cpp)
  list(REMOVE_ITEM RQ_GLES2_SOURCES ${RQ_DIR}/es2/RQES2ShaderBuilder.cpp)
  list(APPEND RQ_GLES2_SOURCES ${RENDERER_DIR}/glue/rwmbr_gl.cpp)
  file(GLOB RQ_VULKAN_SOURCES ${RQ_DIR}/vulkan/*.cpp)
  file(GLOB RENDERER_SOURCES ${RENDERER_DIR}/RWMBR/SDK/driver/mbr/*.cpp ${RQ_DIR}/*.cpp
       ${RQ_DIR}/es2/RQES2ShaderBuilder.cpp ${RENDERER_DIR}/RWMBR/SDK/gl2toes2/*.cpp
       ${RENDERER_DIR}/RWMBR/SDK/world/pipe/p2/mbr/*.cpp ${RENDERER_DIR}/RWMBR/SDK/src/pipe/p2/mbr/*.cpp
       ${RENDERER_DIR}/RWMBR/SDK/plugin/skin2/mbr/*.cpp ${RENDERER_DIR}/RWMBR/SDK/plugin/matfx/mbr/*.cpp
       ${RENDERER_DIR}/glue/*.cpp)
  list(REMOVE_ITEM RENDERER_SOURCES ${RQ_DIR}/RQBackendTable.cpp ${RQ_DIR}/RQBackend.cpp ${RQ_GLES2_SOURCES})
set(RQ_BACKENDS "gles2|gles2_|GL ES 2 (rq/es2)|0|RQ_GLES2_SOURCES")
    list(APPEND RQ_BACKENDS "vulkan|vk_|Vulkan (rq/vulkan)|1|RQ_VULKAN_SOURCES")

    add_library(gtasa_rq_dispatch OBJECT ${RQ_DIR}/RQBackend.cpp)
    target_link_libraries(gtasa_rq_dispatch PRIVATE gtasa_port_flags)
    target_include_directories(gtasa_rq_dispatch PRIVATE ${RENDERER_DIR} ${CMAKE_CURRENT_BINARY_DIR}/rq)
    set_source_files_properties(${RQ_DIR}/RQBackend.cpp ${RQ_DIR}/RQBackendTable.cpp ${RQ_GLES2_SOURCES}
                                ${RQ_VULKAN_SOURCES} PROPERTIES COMPILE_OPTIONS "-std=gnu++11;-w")
    set(RQ_BACKEND_LIST "")
    set(RQ_BACKEND_OBJECTS)
    foreach(backend ${RQ_BACKENDS})
      string(REPLACE "|" ";" fields "${backend}")
      list(GET fields 0 name)
      list(GET fields 1 prefix)
      list(GET fields 2 description)
      list(GET fields 3 vulkan_window)
      list(GET fields 4 sources)
      string(APPEND RQ_BACKEND_LIST " RQ_BACKEND(\"${name}\", ${prefix})")
      add_library(gtasa_rq_${name} OBJECT ${${sources}} ${RQ_DIR}/RQBackendTable.cpp)
      target_link_libraries(gtasa_rq_${name} PRIVATE gtasa_port_flags SDL2::SDL2)
      if(vulkan_window)
        target_include_directories(gtasa_rq_${name} PRIVATE ${SHADERC_INCLUDE_DIR} ${volk_src_SOURCE_DIR})
        target_link_libraries(gtasa_rq_${name} PRIVATE adrenotools)
        target_compile_definitions(gtasa_rq_${name} PRIVATE VK_USE_PLATFORM_ANDROID_KHR)
      endif()
      target_include_directories(gtasa_rq_${name} PRIVATE ${RENDERER_DIR} ${REPO_ROOT}/src/Game ${REPO_ROOT}/src/RenderWare)
      target_compile_definitions(gtasa_rq_${name} PRIVATE "RQ_BACKEND_DESCRIPTION=\"${description}\""
                                 RQ_BACKEND_VULKAN_WINDOW=${vulkan_window})
      # the set's objects renamed one by one into rq/<name>/ (tools/prefix-backend.py), under their own file names
      set(out_dir ${CMAKE_CURRENT_BINARY_DIR}/rq/${name})
      set(outs)
      foreach(source ${${sources}} ${RQ_DIR}/RQBackendTable.cpp)
        get_filename_component(source_name ${source} NAME)
        list(APPEND outs ${out_dir}/${source_name}${CMAKE_CXX_OUTPUT_EXTENSION})
      endforeach()
      add_custom_command(OUTPUT ${outs}
        COMMAND ${Python3_EXECUTABLE} ${PORT_LINUX}/tools/prefix-backend.py --prefix ${prefix}
                --out-dir ${out_dir} --nm ${CMAKE_NM}
                --objcopy ${CMAKE_OBJCOPY} --dispatchers $<TARGET_OBJECTS:gtasa_rq_dispatch>
                $<TARGET_OBJECTS:gtasa_rq_${name}>
        DEPENDS gtasa_rq_${name} gtasa_rq_dispatch $<TARGET_OBJECTS:gtasa_rq_${name}>
                $<TARGET_OBJECTS:gtasa_rq_dispatch> ${PORT_LINUX}/tools/prefix-backend.py
        COMMAND_EXPAND_LISTS VERBATIM)
      list(APPEND RQ_BACKEND_OBJECTS ${outs})
    endforeach()
set_source_files_properties(${RQ_BACKEND_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rq)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/rq/rq_backends.h "#define GTASA_RQ_BACKENDS${RQ_BACKEND_LIST}\n")
add_library(gtasa_renderer OBJECT ${RENDERER_SOURCES})
target_link_libraries(gtasa_renderer PRIVATE gtasa_port_flags SDL2::SDL2)
target_include_directories(gtasa_renderer PRIVATE ${RENDERER_DIR} ${CMAKE_CURRENT_BINARY_DIR}/rq ${REPO_ROOT}/src/Game ${REPO_ROOT}/src/RenderWare)
set_source_files_properties(${RENDERER_SOURCES} PROPERTIES COMPILE_OPTIONS "-std=gnu++11;-w")
set_property(SOURCE ${RENDERER_DIR}/RWMBR/SDK/gl2toes2/ImplShaderCache.cpp APPEND PROPERTY COMPILE_OPTIONS ${GAME_CXX_OPTIONS})

# ---- the platform layer --------------------------------------------------

set(WINDOW_SOURCE ${PORT_LINUX}/platform/window_sdl2.cpp
                  ${PORT_LINUX}/platform/render_check_vulkan.cpp
                  ${PORT_LINUX}/platform/select_dialog_sdl2.cpp)
set(RENDER_SOURCE ${PORT_LINUX}/stubs/render_null.cpp
                  ${PORT_LINUX}/renderer/pipes/CustomBuildingDNPipeline.cpp
                  ${PORT_LINUX}/renderer/pipes/CustomBuildingPipeline.cpp
                  ${PORT_LINUX}/renderer/pipes/CustomCarEnvMapPipeline.cpp)
set(PLATFORM_GAME_SOURCES
    ${PORT_LINUX}/platform/osw_linux.cpp
    ${PORT_LINUX}/platform/cdstream_linux.cpp
    ${PORT_LINUX}/platform/aliases.cpp
    ${WINDOW_SOURCE}
    ${RENDER_SOURCE}
    ${PORT_LINUX}/stubs/usertracks_null.cpp)
set(PLATFORM_SOURCES
    ${PORT_LINUX}/platform/win32.cpp
    ${PORT_LINUX}/platform/crt.c
    ${PORT_LINUX}/platform/paths.cpp
    ${PORT_LINUX}/platform/settings.cpp
    ${PORT_LINUX}/platform/dinput_port.cpp
    ${PORT_LINUX}/platform/diagnostics.cpp
    ${PORT_LINUX}/platform/hang_watchdog.cpp
    ${PORT_LINUX}/platform/modloader.cpp
    ${PORT_LINUX}/platform/mission_tools.cpp
    ${PORT_LINUX}/audio/dsound_openal.cpp
    ${REPO_ROOT}/port/android/platform/android_compat.c
    ${PORT_LINUX}/stubs/movie_null.cpp
    ${PLATFORM_GAME_SOURCES})

add_library(gtasa_platform OBJECT ${PLATFORM_SOURCES})
target_link_libraries(gtasa_platform PRIVATE gtasa_port_flags SDL2::SDL2 openal adrenotools)
target_include_directories(gtasa_platform PRIVATE ${REPO_ROOT}/src/Game ${REPO_ROOT}/src/RenderWare)
foreach(source ${PLATFORM_GAME_SOURCES})
    set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS ${GAME_CXX_OPTIONS})
endforeach()
set_property(SOURCE ${PORT_LINUX}/platform/window_sdl2.cpp APPEND PROPERTY COMPILE_DEFINITIONS GTASA_PORT_VULKAN)
set_property(SOURCE ${PORT_LINUX}/platform/render_check_vulkan.cpp APPEND PROPERTY COMPILE_OPTIONS "-std=gnu++11")
set_property(SOURCE ${PORT_LINUX}/platform/diagnostics.cpp APPEND PROPERTY COMPILE_DEFINITIONS GTASA_PORT_SDL2)
set_property(SOURCE ${PORT_LINUX}/stubs/render_null.cpp APPEND PROPERTY COMPILE_DEFINITIONS GTASA_PORT_GLES2)

add_custom_target(gtasa_rq_prefixed DEPENDS ${RQ_BACKEND_OBJECTS})
set(GTASA_CORE_OBJECTS
    $<TARGET_OBJECTS:gtasa_game>
    $<TARGET_OBJECTS:gtasa_renderware>
    $<TARGET_OBJECTS:gtasa_thirdparty>
    $<TARGET_OBJECTS:gtasa_renderer>
    $<TARGET_OBJECTS:gtasa_rq_dispatch>
    ${RQ_BACKEND_OBJECTS}
    $<TARGET_OBJECTS:gtasa_platform>
    PARENT_SCOPE)
