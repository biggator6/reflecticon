# The V-Verb plugin. Hosts key saved sessions on the manufacturer and plugin codes: never change them
# once released. Rflx is shared by every reflecticon plugin (the 224 first used it).
#
# Under MSVC (the Windows plugins) the interpreter uses the portable fallbacks of
# core/sharc/sharc_port.hpp (128-bit integers, bit scans, no threaded dispatch). The SHARC translator (JIT)
# is built for arm64 (not under MSVC) and for x86-64; elsewhere, and on an x86-64 processor without AVX, the
# interpreter runs alone (same results, more CPU). core/SOURCE.md has both.

# ARM side: the vendored SkyEmu core (unmodified, core/arm7/vendor/skyemu) in its one C file
add_library(vverb_arm7 STATIC core/arm7/arm7_core.c)
set_target_properties(vverb_arm7 PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
target_include_directories(vverb_arm7 PRIVATE core/arm7/vendor/skyemu)
target_compile_options(vverb_arm7 PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/O2 /w,-O2 -w>)

# AsmJit (zlib licence, core/sharc/vendor/asmjit), only for an arm64 or x86-64 target, with that
# target's backend alone
set(VVERB_JIT "")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(VVERB_CPU "${CMAKE_OSX_ARCHITECTURES}")
elseif(MSVC)
    set(VVERB_CPU "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")   # the target: X86, x64, ARM64
else()
    set(VVERB_CPU "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(VVERB_CPU MATCHES "^(arm64|aarch64|ARM64)$" AND NOT MSVC)
    set(VVERB_JIT arm)
elseif(VVERB_CPU MATCHES "^(x86_64|AMD64|amd64|x64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(VVERB_JIT x86)
endif()
if(VVERB_JIT)
    file(GLOB VVERB_ASMJIT_SRC CONFIGURE_DEPENDS
         core/sharc/vendor/asmjit/asmjit/core/*.cpp
         core/sharc/vendor/asmjit/asmjit/${VVERB_JIT}/*.cpp
         core/sharc/vendor/asmjit/asmjit/support/*.cpp)
    add_library(vverb_asmjit STATIC ${VVERB_ASMJIT_SRC})
    set_target_properties(vverb_asmjit PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_definitions(vverb_asmjit PUBLIC ASMJIT_STATIC ASMJIT_NO_COMPILER ASMJIT_NO_BUILDER
        $<IF:$<STREQUAL:${VVERB_JIT},x86>,ASMJIT_NO_AARCH64,ASMJIT_NO_X86>)
    target_include_directories(vverb_asmjit PUBLIC core/sharc/vendor/asmjit)
    target_compile_options(vverb_asmjit PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/O2 /w,-O2 -w>)
endif()

# The unit: the A7S board, the SHARC board and interpreter (+ translator), the link between them.
# -frounding-math (MSVC: /fp:strict): the interpreter runs host float arithmetic in round-toward-zero
# (core/SOURCE.md), so the compiler must neither fold it nor contract it into FMAs.
add_library(vverb_unit STATIC
    core/arm7/vv_system.cpp
    core/sharc/sharc_core.cpp
    core/sharc/sharc_decode.cpp
    core/sharc/sharc_board.cpp
    core/sharc/sharc_jit.cpp
    core/vverb_unit.cpp)
set_target_properties(vverb_unit PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_features(vverb_unit PUBLIC cxx_std_17)
target_compile_options(vverb_unit PRIVATE
    $<IF:$<CXX_COMPILER_ID:MSVC>,/O2 /fp:strict /wd4100 /wd4244 /wd4267,-O2 -fno-strict-aliasing -frounding-math -ffp-contract=off -Wno-unused-parameter>)
target_link_libraries(vverb_unit PUBLIC vverb_arm7)
if(VVERB_JIT)
    target_link_libraries(vverb_unit PRIVATE vverb_asmjit)
else()
    target_compile_definitions(vverb_unit PUBLIC SH_NO_JIT)
endif()

add_machine_plugin(vverb
    PRODUCT_NAME "ReflecticonVVerb"
    PLUGIN_NAME "Reflecticon V-Verb"
    COMPANY_NAME "joelanders"
    BUNDLE_ID "net.joelanders.reflecticon.vverb"
    MANUFACTURER_CODE Rflx
    PLUGIN_CODE Vv24
    VST3_CATEGORIES Fx Reverb
    RELEASE_ROMS "Behringer REV2496 v1.2: the 512 KB flash image `rev2496_1-2.bin`"
    SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/plugin/vverb_plugin.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/plugin/vverb_machine.cpp
    LINK vverb_unit)

# check_machine FIRMWARE_DIR: the kit's host checks, power-on, program changes by MIDI, the
# interpreter against the translator, CPU use. JUCE-free; needs the user's flash image.
add_executable(vverb_check_machine tests/check_machine.cpp plugin/vverb_machine.cpp)
target_link_libraries(vverb_check_machine PRIVATE vverb_unit)
target_compile_options(vverb_check_machine PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/O2,-O2 -g -Wall>)

# The SHARC interpreter's host-float fast path against its software float path: no firmware needed.
add_executable(vverb_float_check tests/float_check.cpp)
target_compile_options(vverb_float_check PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/O2 /fp:strict,-O2 -frounding-math -ffp-contract=off>)
add_test(NAME vverb_float_check COMMAND vverb_float_check)

# The SHARC translator against the interpreter on random programs: no firmware needed.
add_executable(vverb_jit_check tests/jit_check.cpp)
target_link_libraries(vverb_jit_check PRIVATE vverb_unit)
target_compile_options(vverb_jit_check PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/O2,-O2>)
add_test(NAME vverb_jit_check COMMAND vverb_jit_check)
