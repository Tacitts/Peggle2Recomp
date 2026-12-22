cmake_minimum_required(VERSION 3.20)
project(Peggle2Recomp CXX)

# Static library of the recompiled guest code (recomp/ppc). The runtime/executable
# that links against it does not exist yet; this target proves the code compiles.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(PPC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../ppc)
set(SIMDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/XenonRecomp/thirdparty/simde)

file(GLOB PPC_SOURCES ${PPC_DIR}/ppc_recomp.*.cpp ${PPC_DIR}/ppc_func_mapping.cpp)

set(PEGGLE2_CPU "sandybridge" CACHE STRING "CPU target for guest and runtime (x86_64 only)")
set_property(CACHE PEGGLE2_CPU PROPERTY STRINGS sandybridge haswell native)
option(PEGGLE2_PGO_GENERATE "Collect LLVM profile counters" OFF)
set(PEGGLE2_PGO_USE "" CACHE FILEPATH "Merged LLVM .profdata for optimization")
if(PEGGLE2_PGO_GENERATE AND PEGGLE2_PGO_USE)
    message(FATAL_ERROR "Use separate profile generation and use builds")
endif()
if(PEGGLE2_PGO_USE AND NOT EXISTS "${PEGGLE2_PGO_USE}")
    message(FATAL_ERROR "PEGGLE2_PGO_USE profile not found: ${PEGGLE2_PGO_USE}")
endif()

function(peggle2_optimize target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /clang:-march=${PEGGLE2_CPU})
        if(PEGGLE2_PGO_GENERATE)
            target_compile_options(${target} PRIVATE /clang:-fprofile-instr-generate)
        elseif(PEGGLE2_PGO_USE)
            get_filename_component(pgo_use_abs "${PEGGLE2_PGO_USE}" REALPATH)
            target_compile_options(${target} PRIVATE "/clang:-fprofile-instr-use=${pgo_use_abs}")
            get_target_property(sources ${target} SOURCES)
            set_property(SOURCE ${sources} APPEND PROPERTY OBJECT_DEPENDS "${pgo_use_abs}")
        endif()
    else()
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
            target_compile_options(${target} PRIVATE -march=${PEGGLE2_CPU})
        endif()
        if(PEGGLE2_PGO_GENERATE)
            target_compile_options(${target} PRIVATE -fprofile-instr-generate)
        elseif(PEGGLE2_PGO_USE)
            get_filename_component(pgo_use_abs "${PEGGLE2_PGO_USE}" REALPATH)
            target_compile_options(${target} PRIVATE "-fprofile-instr-use=${pgo_use_abs}")
            get_target_property(sources ${target} SOURCES)
            set_property(SOURCE ${sources} APPEND PROPERTY OBJECT_DEPENDS "${pgo_use_abs}")
        endif()
    endif()
endfunction()

add_library(Peggle2Recomp STATIC ${PPC_SOURCES})
peggle2_optimize(Peggle2Recomp)
target_include_directories(Peggle2Recomp PUBLIC ${PPC_DIR} ${SIMDE_DIR})
if(MSVC)
    target_compile_options(Peggle2Recomp PRIVATE
        $<$<CONFIG:Release>:/O2>
        /clang:-fno-strict-aliasing
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        # Line tables only: lets the crash reporter map a host address back to the generated
        # source line, whose comment carries the guest instruction address.
        /clang:-gline-tables-only
        /Z7
    )
else()
    target_compile_options(Peggle2Recomp PRIVATE
        $<$<CONFIG:Release>:-O2>
        -fno-strict-aliasing
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        -gline-tables-only
    )
endif()
