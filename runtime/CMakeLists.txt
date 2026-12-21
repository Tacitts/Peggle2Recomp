cmake_minimum_required(VERSION 3.20)
project(Peggle2 CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# XenonUtils (XEX loading) and the recompiled guest code library.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp xenonrecomp EXCLUDE_FROM_ALL)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../lib guestlib)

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
target_compile_options(XenosShaderRecompiler PRIVATE $<$<CONFIG:Release>:/O2> /FI${XENOS}/XenosRecomp/pch.h -Wno-switch -Wno-unused-variable)

# shader_common.h as a string literal for the translator (shader_common_text.inc).
file(READ ${XENOS}/XenosRecomp/shader_common.h SHADER_COMMON_TEXT)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/shader_common_text.inc "R\"__XENOS__(${SHADER_COMMON_TEXT})__XENOS__\"\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${XENOS}/XenosRecomp/shader_common.h)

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
    settings_overlay.cpp
    skip_intro.cpp
    render.cpp
    draw.cpp
    xenos_shader.cpp
    zlib_native.cpp
    settings.cpp
    achievements.cpp
    install.cpp
    updater.cpp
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
    generated/import_stubs.cpp
)
target_include_directories(Peggle2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp/thirdparty/tomlplusplus/vendor)

# Dear ImGui (MIT) for the F1 settings overlay (settings_overlay.cpp): third_party/imgui, v1.91.5.
set(IMGUI ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui)
add_library(imgui STATIC ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
    ${IMGUI}/backends/imgui_impl_win32.cpp ${IMGUI}/backends/imgui_impl_dx12.cpp)
target_include_directories(imgui PUBLIC ${IMGUI})
target_compile_definitions(imgui PUBLIC NOMINMAX)
target_compile_options(imgui PRIVATE $<$<CONFIG:Release>:/O2>)
target_link_libraries(imgui PUBLIC d3dcompiler dxgi)
target_link_libraries(Peggle2 PRIVATE imgui)

# Optional: RecompLauncher Achievements SDK (third_party/RecompAchievements/sdk).
# Stays idle when launched outside RecompLauncher; forwards native Xbox 360 unlocks when inside it.
set(RL_ACH_SDK ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/RecompAchievements/sdk)
if (EXISTS "${RL_ACH_SDK}/CMakeLists.txt")
    add_subdirectory(${RL_ACH_SDK} rl_achievements)
    target_compile_options(rl_achievements PRIVATE $<$<CONFIG:Release>:/O2>)
    target_compile_definitions(Peggle2 PRIVATE PEGGLE2_HAVE_RL_ACHIEVEMENTS)
    target_link_libraries(Peggle2 PRIVATE rl_achievements)
    message(STATUS "RecompAchievements SDK enabled")
endif()

# Port version for the updater and the launcher: the nearest git tag (or the commit), "dev" without git.
find_package(Git QUIET)
set(PEGGLE2_VERSION "dev")
if (GIT_FOUND)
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
target_compile_definitions(Peggle2 PRIVATE NOMINMAX)
target_compile_options(Peggle2 PRIVATE $<$<CONFIG:Release>:/O2> -Wno-unused-parameter /Z7)
peggle2_optimize(Peggle2)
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
target_link_libraries(Peggle2 PRIVATE Peggle2Recomp XenonUtils XenosShaderRecompiler ws2_32 dbghelp xinput winmm)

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
# The static library's name varies by zlib version / port (libzs.lib for vcpkg's zlib 1.4).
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
