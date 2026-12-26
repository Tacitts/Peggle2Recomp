cmake_minimum_required(VERSION 3.20)
project(Peggle2 CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# XenonUtils (XEX loading) and the recompiled guest code library.
option(PEGGLE2_RUNTIME_ONLY_CHECK "Build runtime against stub guest code for CI compile/link verification" OFF)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp xenonrecomp EXCLUDE_FROM_ALL)
if(PEGGLE2_RUNTIME_ONLY_CHECK)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/import_func_slots.inc" "{ 0, 0, nullptr },\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/import_vars.inc" "{ 0, nullptr },\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ppc_config.h"
"#pragma once
#ifndef PPC_CONFIG_H_INCLUDED
#define PPC_CONFIG_H_INCLUDED
#define PPC_IMAGE_BASE 0x82000000ull
#define PPC_IMAGE_SIZE 0xDF0000ull
#define PPC_CODE_BASE 0x82140000ull
#define PPC_CODE_SIZE 0x76F6A8ull
#endif
")
    file(GLOB _ci_rt_srcs "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/dlc/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/dlc/*.h")
    set(_ci_cxx_syms "_xstart")
    set(_ci_c_syms "")
    foreach(_f IN LISTS _ci_rt_srcs)
        file(READ "${_f}" _txt)
        string(REGEX MATCHALL "(__imp__[A-Za-z0-9_]+|sub_[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]|(TRACE_FUNC|CAPTURE_SHADER_ARGS)\\([0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f])" _hits "${_txt}")
        foreach(_h IN LISTS _hits)
            if(_h MATCHES "^(TRACE_FUNC|CAPTURE_SHADER_ARGS)\\(([0-9A-Fa-f]+)$")
                list(APPEND _ci_cxx_syms "sub_${CMAKE_MATCH_2}")
                list(APPEND _ci_c_syms "__imp__sub_${CMAKE_MATCH_2}")
            elseif(_h MATCHES "^__imp__sub_")
                list(APPEND _ci_c_syms "${_h}")
            elseif(_h MATCHES "^sub_")
                list(APPEND _ci_cxx_syms "${_h}")
                list(APPEND _ci_c_syms "__imp__${_h}")
            else()
                list(APPEND _ci_cxx_syms "${_h}")
            endif()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _ci_cxx_syms)
    list(REMOVE_DUPLICATES _ci_c_syms)
    set(_ci_stub_src "#include \"ppc_config.h\"\n#include \"ppc_context.h\"\n#define CI_WEAK_CXX(name) PPC_WEAK_FUNC(name) { (void)ctx; (void)base; }\n#define CI_WEAK_C(name) extern \"C\" __attribute__((weak)) PPC_FUNC(name) { (void)ctx; (void)base; }\n")
    foreach(_sym IN LISTS _ci_cxx_syms)
        string(APPEND _ci_stub_src "CI_WEAK_CXX(${_sym})\n")
    endforeach()
    foreach(_sym IN LISTS _ci_c_syms)
        string(APPEND _ci_stub_src "CI_WEAK_C(${_sym})\n")
    endforeach()
    string(APPEND _ci_stub_src "PPCFuncMapping PPCFuncMappings[] = { { 0, nullptr } };\nvoid RegisterImportStubs() {}\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ppc_ci_stub.cpp" "${_ci_stub_src}")
    add_library(Peggle2Recomp STATIC "${CMAKE_CURRENT_BINARY_DIR}/ppc_ci_stub.cpp")
    target_include_directories(Peggle2Recomp PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp/XenonUtils"
        "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp/thirdparty/simde")
    function(peggle2_optimize target)
    endfunction()
    set(PEGGLE2_IMPORT_STUBS "")
else()
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../lib guestlib)
    set(PEGGLE2_IMPORT_STUBS generated/import_stubs.cpp)
endif()

# XenosRecomp's shader translator, built into the runtime to translate draw shaders on the fly.
set(XENOS ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenosRecomp)
add_library(XenosShaderRecompiler STATIC ${XENOS}/XenosRecomp/shader_recompiler.cpp)
target_include_directories(XenosShaderRecompiler PUBLIC
    ${XENOS}/XenosRecomp
    ${XENOS}/thirdparty/fmt/include
    ${XENOS}/thirdparty/dxc-bin/inc
    ${XENOS}/thirdparty/smol-v/source
    ${XENOS}/thirdparty/xxHash
    ${XENOS}/thirdparty/zstd/lib)
target_compile_definitions(XenosShaderRecompiler PUBLIC FMT_HEADER_ONLY NOMINMAX _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(XenosShaderRecompiler PRIVATE $<$<CONFIG:Release>:/O2> /FI${XENOS}/XenosRecomp/pch.h -Wno-switch -Wno-unused-variable)
else()
    target_compile_options(XenosShaderRecompiler PRIVATE $<$<CONFIG:Release>:-O2> -include ${CMAKE_CURRENT_SOURCE_DIR}/xenos_pch.h -Wno-switch -Wno-unused-variable)
endif()

# shader_common.h as a string literal for the translator (shader_common_text.inc).
file(READ ${XENOS}/XenosRecomp/shader_common.h SHADER_COMMON_TEXT)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/shader_common_text.inc "R\"__XENOS__(${SHADER_COMMON_TEXT})__XENOS__\"\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${XENOS}/XenosRecomp/shader_common.h)

if(WIN32)
    set(PEGGLE2_RENDER_SOURCES render.cpp draw.cpp)
else()
    set(PEGGLE2_RENDER_SOURCES render_vk.cpp draw_vk.cpp)
endif()

add_executable(Peggle2
    main.cpp
    memory.cpp
    kernel.cpp
    fs.cpp
    threads.cpp
    gpu.cpp
    audio.cpp
    hooks.cpp
    xam.cpp
    content.cpp
    xma.cpp
    xmsg.cpp
    net.cpp
    input.cpp
    mouse_aim.cpp
    area_nav.cpp
    button_prompts.cpp
    settings_overlay.cpp
    skip_intro.cpp
    ${PEGGLE2_RENDER_SOURCES}
    xenos_shader.cpp
    zlib_native.cpp
    settings.cpp
    achievements.cpp
    install.cpp
    updater.cpp
    update_files.cpp
    hd_pack.cpp
    ps4/fpkg.cpp
    ps4/rsb.cpp
    ps4/rton.cpp
    ps4/ptx.cpp
    ps4/hd_builder.cpp
    ps4/dlc_convert.cpp
    ps4/dlc_audio.cpp
    ps4/dlc_builder.cpp
    dlc/peggle2_dlc.cpp
    dlc/peggle2_dlc_engine.cpp
    dlc/peggle2_dlc_jimmy.cpp
    dlc/peggle2_dlc_lobby.cpp
    dlc/peggle2_dlc_master_select.cpp
    dlc/peggle2_dlc_windy.cpp
    dlc/peggle2_dlc_achievements.cpp
    ${PEGGLE2_IMPORT_STUBS}
)
target_include_directories(Peggle2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp/thirdparty/tomlplusplus/vendor)

# Dear ImGui (MIT) for the F1 settings overlay (settings_overlay.cpp): third_party/imgui, v1.91.5.
set(IMGUI ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui)
if(WIN32)
    add_library(imgui STATIC ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
        ${IMGUI}/backends/imgui_impl_win32.cpp ${IMGUI}/backends/imgui_impl_dx12.cpp)
    target_include_directories(imgui PUBLIC ${IMGUI})
    target_compile_definitions(imgui PUBLIC NOMINMAX PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
    # Use the same controller API on all platforms. Only SDL's input and event
    # subsystems are initialized on Windows. Keep the runtime self-contained.
    include(FetchContent)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
    set(SDL_FORCE_STATIC_VCRT ON CACHE BOOL "" FORCE)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(SDL2
        URL https://www.libsdl.org/release/SDL2-2.32.10.zip
        URL_HASH SHA256=12b2dc2eb8f2836100a7916b5d394a0c82f1f7e32693f95f98305403af242f08)
    FetchContent_MakeAvailable(SDL2)
    target_link_libraries(Peggle2 PRIVATE SDL2::SDL2-static)
    target_compile_options(imgui PRIVATE $<$<CONFIG:Release>:/O2>)
    target_link_libraries(imgui PUBLIC d3dcompiler dxgi)
else()
    find_package(Vulkan REQUIRED)
    find_package(PkgConfig QUIET)
    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND AND PkgConfig_FOUND)
        pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
        set(PEGGLE2_SDL2_TARGET PkgConfig::SDL2)
    elseif(TARGET SDL2::SDL2)
        set(PEGGLE2_SDL2_TARGET SDL2::SDL2)
    else()
        find_package(SDL2 REQUIRED)
        set(PEGGLE2_SDL2_TARGET ${SDL2_LIBRARIES})
    endif()

    add_library(imgui STATIC ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
        ${IMGUI}/backends/imgui_impl_sdl2.cpp)
    target_include_directories(imgui PUBLIC ${IMGUI})
    if(SDL2_INCLUDE_DIRS)
        target_include_directories(imgui PUBLIC ${SDL2_INCLUDE_DIRS})
    endif()
    target_compile_options(imgui PRIVATE $<$<CONFIG:Release>:-O2>)
    target_link_libraries(imgui PUBLIC Vulkan::Vulkan ${PEGGLE2_SDL2_TARGET})
endif()
target_link_libraries(Peggle2 PRIVATE imgui)

# Optional: RecompLauncher Achievements SDK (third_party/RecompAchievements/sdk).
# Stays idle when launched outside RecompLauncher; forwards native Xbox 360 unlocks when inside it.
set(RL_ACH_SDK ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/RecompAchievements/sdk)
if (EXISTS "${RL_ACH_SDK}/CMakeLists.txt")
    add_subdirectory(${RL_ACH_SDK} rl_achievements)
    if(MSVC)
        target_compile_options(rl_achievements PRIVATE $<$<CONFIG:Release>:/O2>)
    else()
        target_compile_options(rl_achievements PRIVATE $<$<CONFIG:Release>:-O2>)
    endif()
    target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_RL_ACHIEVEMENTS)
    target_link_libraries(Peggle2 PRIVATE rl_achievements)
    message(STATUS "RecompAchievements SDK enabled")
endif()

# Port version for the updater and the launcher: the nearest git tag (or the commit), "dev" without git.
set(PEGGLE2_VERSION_OVERRIDE "" CACHE STRING "Optional explicit port version string (e.g. v0.5.3)")
find_package(Git QUIET)
set(PEGGLE2_VERSION "dev")
if (PEGGLE2_VERSION_OVERRIDE)
    set(PEGGLE2_VERSION "${PEGGLE2_VERSION_OVERRIDE}")
elseif (GIT_FOUND)
    execute_process(COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
                    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} OUTPUT_VARIABLE PEGGLE2_GIT_VERSION
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE PEGGLE2_GIT_RESULT)
    if (PEGGLE2_GIT_RESULT EQUAL 0 AND PEGGLE2_GIT_VERSION)
        set(PEGGLE2_VERSION "${PEGGLE2_GIT_VERSION}")
    endif()
endif()
set_source_files_properties(updater.cpp achievements.cpp PROPERTIES COMPILE_DEFINITIONS "PEGGLE2_VERSION=\"${PEGGLE2_VERSION}\"")
message(STATUS "Peggle 2 port version: ${PEGGLE2_VERSION}")
option(PEGGLE2_DEV_TOOLS "Enable hardware write watchpoint (WatchGuestWrite)" OFF)
if (PEGGLE2_DEV_TOOLS)
    target_compile_definitions(Peggle2 PRIVATE PEGGLE2_DEV_TOOLS)
endif()
option(PEGGLE2_ASAN "Enable AddressSanitizer on runtime targets (diagnostic build)" OFF)
target_compile_definitions(Peggle2 PRIVATE NOMINMAX)
peggle2_optimize(Peggle2)

if(WIN32)
    target_compile_options(Peggle2 PRIVATE $<$<CONFIG:Release>:/O2> -Wno-unused-parameter /Z7)
    if(PEGGLE2_ASAN)
        target_compile_options(Peggle2 PRIVATE /fsanitize=address -fno-omit-frame-pointer)
        target_compile_options(imgui PRIVATE /fsanitize=address -fno-omit-frame-pointer)
        target_compile_options(XenonUtils PRIVATE /fsanitize=address -fno-omit-frame-pointer)
        target_compile_options(XenosShaderRecompiler PRIVATE /fsanitize=address -fno-omit-frame-pointer)
        if(TARGET rl_achievements)
            target_compile_options(rl_achievements PRIVATE /fsanitize=address -fno-omit-frame-pointer)
        endif()
        execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
                        RESULT_VARIABLE clang_asan_rc
                        OUTPUT_VARIABLE clang_asan_res OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(clang_asan_lib "${clang_asan_res}/lib/windows/clang_rt.asan_dynamic-x86_64.lib")
        set(clang_asan_thunk "${clang_asan_res}/lib/windows/clang_rt.asan_static_runtime_thunk-x86_64.lib")
        set(clang_asan_dll "${clang_asan_res}/lib/windows/clang_rt.asan_dynamic-x86_64.dll")
        if(clang_asan_rc EQUAL 0 AND EXISTS "${clang_asan_lib}" AND EXISTS "${clang_asan_thunk}")
            target_link_libraries(Peggle2 PRIVATE "${clang_asan_lib}" "${clang_asan_thunk}")
            target_link_options(Peggle2 PRIVATE "/wholearchive:${clang_asan_thunk}")
        endif()
        if(clang_asan_rc EQUAL 0 AND EXISTS "${clang_asan_dll}")
            add_custom_command(TARGET Peggle2 POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${clang_asan_dll}" $<TARGET_FILE_DIR:Peggle2>)
        endif()
    endif()
    if(PEGGLE2_PGO_GENERATE)
        execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
                        RESULT_VARIABLE clang_res_rc
                        OUTPUT_VARIABLE clang_resources OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(clang_profile_lib "${clang_resources}/lib/windows/clang_rt.profile-x86_64.lib")
        if(NOT clang_res_rc EQUAL 0 OR NOT EXISTS "${clang_profile_lib}")
            message(FATAL_ERROR "Could not locate Clang profile runtime library: ${clang_profile_lib}")
        endif()
        target_link_libraries(Peggle2 PRIVATE "${clang_profile_lib}")
        target_compile_definitions(Peggle2 PRIVATE PEGGLE2_PGO_GENERATE)
    endif()
    target_compile_options(XenonUtils PRIVATE $<$<CONFIG:Release>:/O2>)
    set_source_files_properties(xenos_shader.cpp PROPERTIES COMPILE_OPTIONS "/FI${XENOS}/XenosRecomp/pch.h;-Wno-switch")
    target_link_options(Peggle2 PRIVATE /DEBUG /PDBALTPATH:%_PDB% /MANIFEST:NO $<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>)
    # A Windows (GUI) program: no console window opens with the launcher or the game. WinMain
    # forwards to RunMain; the log goes to peggle2_runtime.log. PEGGLE2_CONSOLE=1 opens a console.
    set_target_properties(Peggle2 PROPERTIES WIN32_EXECUTABLE ON)
    target_link_libraries(Peggle2 PRIVATE Peggle2Recomp XenonUtils XenosShaderRecompiler ws2_32 dbghelp winmm)

    # Optional: FFmpeg's libavcodec for XMA audio (xma.cpp), from vcpkg at ../vcpkg next to the repo:
    #   vcpkg install "ffmpeg[core,avcodec]:x64-windows-static"
    # Without it the build still works; XMA music and effects stay silent.
    set(PEGGLE2_FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../vcpkg/installed/x64-windows-static" CACHE PATH "vcpkg installed tree with FFmpeg")
    if (EXISTS "${PEGGLE2_FFMPEG_ROOT}/include/libavcodec/avcodec.h")
        target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_FFMPEG)
        target_include_directories(Peggle2 PRIVATE ${PEGGLE2_FFMPEG_ROOT}/include)
        target_link_libraries(Peggle2 PRIVATE ${PEGGLE2_FFMPEG_ROOT}/lib/avcodec.lib ${PEGGLE2_FFMPEG_ROOT}/lib/avutil.lib
            bcrypt mfuuid strmiids ole32 user32)
        message(STATUS "FFmpeg found in ${PEGGLE2_FFMPEG_ROOT}: XMA audio enabled")
    else()
        message(STATUS "FFmpeg not found (${PEGGLE2_FFMPEG_ROOT}): XMA audio disabled")
    endif()

    # Optional: native zlib for the title's inflate() (zlib_native.cpp), from the same vcpkg tree:
    #   vcpkg install "zlib:x64-windows-static"
    # Without it the title's recompiled zlib 1.1.3 is used (slower loading).
    find_library(PEGGLE2_ZLIB_LIB NAMES libzs zs zlibstatic zlib PATHS "${PEGGLE2_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH)
    if (EXISTS "${PEGGLE2_FFMPEG_ROOT}/include/zlib.h" AND PEGGLE2_ZLIB_LIB)
        target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_ZLIB)
        target_include_directories(Peggle2 PRIVATE ${PEGGLE2_FFMPEG_ROOT}/include)
        target_link_libraries(Peggle2 PRIVATE ${PEGGLE2_ZLIB_LIB})
        message(STATUS "zlib found (${PEGGLE2_ZLIB_LIB}): native inflate enabled")
    else()
        message(STATUS "zlib not found (${PEGGLE2_FFMPEG_ROOT}): the title's own zlib is used")
    endif()

    # Windows version metadata + application manifest resource.
    enable_language(RC)
    set(PEGGLE2_VER_MAJOR 0)
    set(PEGGLE2_VER_MINOR 0)
    set(PEGGLE2_VER_PATCH 0)
    if (PEGGLE2_VERSION MATCHES "^v?([0-9]+)\\.([0-9]+)\\.([0-9]+)")
        set(PEGGLE2_VER_MAJOR "${CMAKE_MATCH_1}")
        set(PEGGLE2_VER_MINOR "${CMAKE_MATCH_2}")
        set(PEGGLE2_VER_PATCH "${CMAKE_MATCH_3}")
    endif()
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/peggle2.manifest ${CMAKE_CURRENT_BINARY_DIR}/peggle2.manifest COPYONLY)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/peggle2_version.rc
"#include <winver.h>
1 24 \"peggle2.manifest\"
VS_VERSION_INFO VERSIONINFO
 FILEVERSION ${PEGGLE2_VER_MAJOR},${PEGGLE2_VER_MINOR},${PEGGLE2_VER_PATCH},0
 PRODUCTVERSION ${PEGGLE2_VER_MAJOR},${PEGGLE2_VER_MINOR},${PEGGLE2_VER_PATCH},0
 FILEFLAGSMASK 0x3fL
 FILEFLAGS 0x0L
 FILEOS VOS_NT_WINDOWS32
 FILETYPE VFT_APP
 FILESUBTYPE 0x0L
BEGIN
    BLOCK \"StringFileInfo\"
    BEGIN
        BLOCK \"040904b0\"
        BEGIN
            VALUE \"CompanyName\", \"Peggle2Recomp\"
            VALUE \"FileDescription\", \"Peggle 2 Recompiled\"
            VALUE \"FileVersion\", \"${PEGGLE2_VERSION}\"
            VALUE \"InternalName\", \"Peggle2\"
            VALUE \"LegalCopyright\", \"GPL-3.0-or-later\"
            VALUE \"OriginalFilename\", \"Peggle2.exe\"
            VALUE \"ProductName\", \"Peggle 2 Recompiled\"
            VALUE \"ProductVersion\", \"${PEGGLE2_VERSION}\"
        END
    END
    BLOCK \"VarFileInfo\"
    BEGIN
        VALUE \"Translation\", 0x409, 1200
    END
END
")
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/peggle2_version.rc PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/peggle2.manifest)
    target_sources(Peggle2 PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/peggle2_version.rc)

    # Icon: built from the player's own game files (the XBLA package's 64x64 dashboard logo, extracted
    # to game/SmallLogo.png). No art is kept in this repository; without the file there is no icon.
    set(PEGGLE2_ICON_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../game/SmallLogo.png" CACHE FILEPATH "PNG to build the executable icon from")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if (EXISTS "${PEGGLE2_ICON_SOURCE}" AND Python3_Interpreter_FOUND)
        set(PEGGLE2_ICO "${CMAKE_CURRENT_BINARY_DIR}/peggle2.ico")
        add_custom_command(OUTPUT ${PEGGLE2_ICO}
            COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/../tools/make_icon.py ${PEGGLE2_ICON_SOURCE} ${PEGGLE2_ICO}
            DEPENDS ${PEGGLE2_ICON_SOURCE} ${CMAKE_CURRENT_SOURCE_DIR}/../tools/make_icon.py
            COMMENT "Building the icon from the game's logo")
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/peggle2_icon.rc "1 ICON \"peggle2.ico\"\n")
        set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/peggle2_icon.rc PROPERTIES OBJECT_DEPENDS ${PEGGLE2_ICO})
        target_sources(Peggle2 PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/peggle2_icon.rc)
        message(STATUS "Icon: from ${PEGGLE2_ICON_SOURCE}")
    else()
        message(STATUS "Icon: none (game/SmallLogo.png not found)")
    endif()

    # DXC runtime (loaded by xenos_shader.cpp) next to the executable.
    add_custom_command(TARGET Peggle2 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XENOS}/thirdparty/dxc-bin/bin/x64/dxcompiler.dll $<TARGET_FILE_DIR:Peggle2>
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XENOS}/thirdparty/dxc-bin/bin/x64/dxil.dll $<TARGET_FILE_DIR:Peggle2>)
else()
    # Linux & macOS (Vulkan + SDL2 + MoltenVK on macOS)
    target_compile_options(Peggle2 PRIVATE $<$<CONFIG:Release>:-O2> -Wno-unused-parameter)
    target_compile_options(XenonUtils PRIVATE $<$<CONFIG:Release>:-O2>)
    set_source_files_properties(xenos_shader.cpp PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/xenos_pch.h;-Wno-switch")
    find_package(Threads REQUIRED)
    target_link_libraries(Peggle2 PRIVATE Peggle2Recomp XenonUtils XenosShaderRecompiler Threads::Threads ${CMAKE_DL_LIBS})

    # Optional FFmpeg: prefer static minimal prefix (xma2 + atrac9) when provided so Linux binaries
    # have zero dependency on distro-specific libavcodec.so.XX SONAMEs; fall back to pkg-config.
    set(PEGGLE2_FFMPEG_STATIC_ROOT "" CACHE PATH "Optional static FFmpeg install prefix (lib/libavcodec.a, lib/libavutil.a)")
    if(PEGGLE2_FFMPEG_STATIC_ROOT AND EXISTS "${PEGGLE2_FFMPEG_STATIC_ROOT}/lib/libavcodec.a" AND EXISTS "${PEGGLE2_FFMPEG_STATIC_ROOT}/lib/libavutil.a")
        target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_FFMPEG)
        target_include_directories(Peggle2 PRIVATE "${PEGGLE2_FFMPEG_STATIC_ROOT}/include")
        target_link_libraries(Peggle2 PRIVATE "${PEGGLE2_FFMPEG_STATIC_ROOT}/lib/libavcodec.a" "${PEGGLE2_FFMPEG_STATIC_ROOT}/lib/libavutil.a")
        message(STATUS "FFmpeg found (static ${PEGGLE2_FFMPEG_STATIC_ROOT}): XMA & ATRAC9 audio enabled")
    else()
        if(PkgConfig_FOUND)
            pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil)
        endif()
        if(FFMPEG_FOUND)
            target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_FFMPEG)
            target_link_libraries(Peggle2 PRIVATE PkgConfig::FFMPEG)
            message(STATUS "FFmpeg found via pkg-config: XMA & ATRAC9 audio enabled")
        else()
            message(STATUS "FFmpeg not found: XMA audio disabled")
        endif()
    endif()

    # Optional zlib (native inflate + PNG screenshots/icons)
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
        target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_ZLIB)
        target_link_libraries(Peggle2 PRIVATE ZLIB::ZLIB)
        message(STATUS "zlib found: native inflate & PNG enabled")
    else()
        message(STATUS "zlib not found: the title's own zlib is used")
    endif()

    # Copy the matching prebuilt DXC shared library next to the executable for runtime HLSL -> SPIR-V.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
        set(PEGGLE2_DXC_ARCH "arm64")
    else()
        set(PEGGLE2_DXC_ARCH "x64")
    endif()
    if(APPLE)
        set(PEGGLE2_DXC_LIB "${XENOS}/thirdparty/dxc-bin/lib/${PEGGLE2_DXC_ARCH}/libdxcompiler.dylib")
        set_target_properties(Peggle2 PROPERTIES
            BUILD_RPATH "@executable_path"
            INSTALL_RPATH "@executable_path")
    else()
        set(PEGGLE2_DXC_LIB "${XENOS}/thirdparty/dxc-bin/lib/${PEGGLE2_DXC_ARCH}/libdxcompiler.so")
        set_target_properties(Peggle2 PROPERTIES
            BUILD_RPATH "\$ORIGIN"
            INSTALL_RPATH "\$ORIGIN")
    endif()
    if(EXISTS "${PEGGLE2_DXC_LIB}")
        add_custom_command(TARGET Peggle2 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PEGGLE2_DXC_LIB}" $<TARGET_FILE_DIR:Peggle2>)
        message(STATUS "DXC runtime: ${PEGGLE2_DXC_LIB}")
    else()
        message(WARNING "DXC shared library not found at ${PEGGLE2_DXC_LIB}")
    endif()
endif()
