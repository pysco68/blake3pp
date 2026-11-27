cmake_minimum_required(VERSION 3.28)

project(blake3pp
  VERSION 0.1.0
  DESCRIPTION "A C++20-and-later BLAKE3 implementation built on std::simd / std::execution idioms"
  LANGUAGES CXX)

# The toolchain files under cmake/toolchains/ normally decide the standard.
# When configured bare (no toolchain, no preset), fall back to the C++20
# baseline the library is written against.
if(NOT DEFINED CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()

# No C++ modules in this project. Beyond being unnecessary, the scanning
# support CMake enables for C++20+ targets adds -fmodules-ts to every GCC
# compile, and GCC 16 trunk's modules machinery ICEs on stdexec's headers.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(BLAKE3PP_BUILD_TESTS "Build blake3pp tests" ${PROJECT_IS_TOP_LEVEL})
option(BLAKE3PP_BUILD_BENCH "Build blake3pp benchmarks" ${PROJECT_IS_TOP_LEVEL})
# The tools (CLI + benchmarks) use mimalloc by default where the platform
# allocator serializes under threads: the parallel paths allocate on
# window/segment granularity, and both musl's mallocng and Windows' UCRT
# heap take a global lock. The LIBRARY stays allocator-neutral, so consumers
# keep full control; this only touches the executables.
#
# Off for wasm (unsupported there) and off on Apple, which is neither of
# the cases the option exists for: libmalloc caches per thread and does
# not serialize, and measurement on an M2 puts mimalloc inside the noise
# (1.86 GiB/s single-threaded either way, 9.4-10.0 pooled either way).
# It is also the one platform that cannot take a real malloc override --
# dyld honors __interpose only in dylibs and the malloc-zone swap crashes
# at load -- so enabling it there buys nothing and costs a global operator
# new/delete replacement whose exported symbols a plain strip(1) removes,
# splitting the program across two allocators. Still selectable by hand.
if(EMSCRIPTEN OR APPLE)
  set(_blake3pp_tool_mimalloc_default OFF)
else()
  set(_blake3pp_tool_mimalloc_default ON)
endif()

option(BLAKE3PP_TOOL_MIMALLOC "Use mimalloc as the allocator for CLI tools and benchmarks" ${_blake3pp_tool_mimalloc_default})

if(BLAKE3PP_TOOL_MIMALLOC AND CMAKE_CXX_FLAGS MATCHES "-fsanitize")
  # Sanitizers interpose the allocator themselves; a second interposer
  # (mimalloc) fights their interceptors and breaks the runtime. The
  # sanitizer owns the heap in those builds.
  message(STATUS "blake3pp: sanitizer build - tool mimalloc disabled")
  set(BLAKE3PP_TOOL_MIMALLOC OFF)
endif()

# Every build type in the matrix defines NDEBUG, so assert() -- the way
# this code states a precondition it cannot express in the type system
# (a blocking poll with nothing owed, a file outliving its driver, a
# reducer node index) -- is compiled out of every lane unless something
# undefines it. The sanitizer lanes are where a violated precondition is
# worth catching, and they already run at the matrix's optimisation
# level, so they take the asserts too. The flag has to arrive as a
# compile option rather than through the toolchain file: the
# configuration's own -DNDEBUG comes after CMAKE_CXX_FLAGS, and target
# options come after both.
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize")
  set(_blake3pp_asserts_default ON)
else()
  set(_blake3pp_asserts_default OFF)
endif()
option(BLAKE3PP_ENABLE_ASSERTS
  "Keep assert() live in optimised builds (default: on for sanitizer builds)"
  ${_blake3pp_asserts_default})
if(BLAKE3PP_ENABLE_ASSERTS)
  if(MSVC)
    add_compile_options(/UNDEBUG)
  else()
    add_compile_options(-UNDEBUG)
  endif()
  message(STATUS "blake3pp: assert() enabled (NDEBUG undefined)")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(GNUInstallDirs)

# --- Hermetic FetchContent (tipi-build/hfc) ----------------------------------
# Shared, content-hash-keyed source cache + isolated per-dependency builds.
# Everything under thirdparty/ is disposable cache (gitignored): one
# population serves every preset build dir and toolchain container, and CI
# caches the whole directory. Pinned by commit, per hfc's own advice.
include(FetchContent)
FetchContent_Populate(hfc
  GIT_REPOSITORY https://github.com/pysco68/hfc.git
  # windows-support branch tip (2026-08-30), rebased to include the
  # SOURCE_SUBDIR precedence fix the interlocked stdexec population relies
  # on. Re-pin to a tipi-build/hfc mainline commit once merged upstream.
  GIT_TAG 8065c13e09624c04b5336ed03fb32d64913276fb
  SOURCE_DIR "${PROJECT_SOURCE_DIR}/thirdparty/cache/hfc/src"
  SUBBUILD_DIR "${PROJECT_SOURCE_DIR}/thirdparty/cache/hfc/subbuild"
  BINARY_DIR "${PROJECT_SOURCE_DIR}/thirdparty/cache/hfc/bin"
)
FetchContent_GetProperties(hfc)
list(APPEND CMAKE_MODULE_PATH "${hfc_SOURCE_DIR}/cmake")
set(HFC_ENABLE_CMAKE_SBOM OFF CACHE BOOL "no SBOM generation for now")

# hfc drives each dependency as an isolated sub-build whose proxy toolchain
# include()s our CMAKE_TOOLCHAIN_FILE but forwards no other cache variables
# unless they are named here. Without this list a compiler or standard chosen
# outside a toolchain file reaches the blake3pp targets and nothing else, and
# mimalloc/xsimd/doctest/CLI11/blake3_upstream quietly configure with CMake's
# defaults instead -- on Windows that meant clang-cl on top of cl.exe-built
# dependencies.
set(HERMETIC_FETCHCONTENT_FORWARDED_CMAKE_VARIABLES
  "CMAKE_PREFIX_PATH"
  "CMAKE_BUILD_TYPE"
  "CMAKE_DEBUG_POSTFIX"
  "CMAKE_EXE_LINKER_FLAGS"
  "CMAKE_C_COMPILER"
  "CMAKE_C_FLAGS"
  "CMAKE_C_COMPILE_FEATURES"
  "CMAKE_C_EXTENSIONS"
  "CMAKE_C_STANDARD"
  "CMAKE_C_STANDARD_REQUIRED"
  "CMAKE_CXX_COMPILER"
  "CMAKE_CXX_FLAGS"
  "CMAKE_CXX_COMPILE_FEATURES"
  "CMAKE_CXX_COMPILER_IMPORT_STD"
  "CMAKE_CXX_EXTENSIONS"
  "CMAKE_CXX_SCAN_FOR_MODULES"
  "CMAKE_CXX_STANDARD"
  "CMAKE_CXX_STANDARD_REQUIRED"
  "BUILD_SHARED_LIBS")

include(HermeticFetchContent)

include(StdFeatures)
include(ArchKernels)

add_library(blake3pp_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  # MSVC-style drivers. /W4 is the sane maximum (/Wall drowns in STL noise),
  # and clang-cl needs it for the same reason cl.exe does: its driver aliases
  # the GNU spelling -Wall to /Wall, i.e. -Weverything, which buries the build
  # in -Wc++98-compat noise about the C++20 the library is written in. /W4
  # maps to -Wall -Wextra under clang-cl, so the two extra GNU-spelled flags
  # below still add up to the set the GNU branch asks for.
  target_compile_options(blake3pp_warnings INTERFACE /W4)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(blake3pp_warnings INTERFACE -Wconversion -Wshadow)
  endif()
else()
  target_compile_options(blake3pp_warnings INTERFACE -Wall -Wextra -Wconversion -Wshadow)
endif()
# The same checks on every compiler. clang's -Wconversion includes
# -Wsign-conversion and -Wshorten-64-to-32; GCC's leaves sign changes out
# in C++, so it is named here. GCC's -Wshadow covers a constructor
# parameter or a local that shadows a member; clang's needs -Wshadow-all
# for those.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(blake3pp_warnings INTERFACE -Wsign-conversion)
endif()
# clang also checks the doc comments (a @param naming no parameter, a
# @return on void) against the declarations they document.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(blake3pp_warnings INTERFACE -Wshadow-all -Wdocumentation)
endif()

# Opt-in: a warning in blake3pp's own code fails the build. Set on the
# plain Linux presets (linux-gcc16-cxx26 and linux-clang22-cxx26, see
# tools/gen-toolchains.py), so a new warning stops the lane that
# introduced it. It applies to blake3pp_warnings and to the externally
# compiled kernels only, never to fetched dependencies, which carry
# warnings of their own on some lanes.
option(BLAKE3PP_WARNINGS_AS_ERRORS
  "Treat warnings in blake3pp's own targets as errors" OFF)
if(BLAKE3PP_WARNINGS_AS_ERRORS)
  if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    target_compile_options(blake3pp_warnings INTERFACE /WX)
  else()
    target_compile_options(blake3pp_warnings INTERFACE -Werror)
  endif()
endif()

# The file-I/O layer needs a filesystem, 64-bit seeks and (on the native
# backends) OS-specific async I/O.  A freestanding target -- an RTOS on a
# microcontroller, say -- has none of that and wants none of the code:
# turn this off and the library is hasher, digest and dispatch only.
option(BLAKE3PP_WITH_IO "Build the file I/O layer (hash_file and friends)" ON)

add_library(blake3pp STATIC
  src/blake3pp.cpp
  # The public kernel seam: the shape check, the built-in tables and
  # check_kernel().
  src/kernel_check.cpp
  # Reading a finished pipeline run off its driver_stats. Unconditional,
  # like the declarations in <blake3pp/trace.hpp>: it names nothing from
  # the file-I/O layer, so a BLAKE3PP_WITH_IO=OFF build still offers it
  # to a caller with counters of its own.
  src/diagnosis.cpp
  # The platform's answer to which CPU a thread is on, for agent records.
  src/trace.cpp
  src/dispatch/dispatch.cpp
  src/dispatch/cpu_detect_x86.cpp
  src/dispatch/cpu_detect_arm.cpp
  src/dispatch/cpu_detect_riscv.cpp
  src/dispatch/cpu_detect_ppc.cpp
  src/dispatch/cpu_detect_s390.cpp
  src/dispatch/cpu_detect_mips.cpp
  src/dispatch/cpu_detect_loongarch.cpp)
if(BLAKE3PP_WITH_IO)
  target_sources(blake3pp PRIVATE
    src/io/file_reader.cpp
    src/io/file_writer.cpp
    src/io/io_driver.cpp
    src/io/io_engines.cpp
    src/io/stream_reader.cpp
    src/io_hash.cpp)
  target_compile_definitions(blake3pp PUBLIC BLAKE3PP_WITH_IO=1)
  # The I/O ring is compiled in only where the SDK has <ioringapi.h>
  # (src/io/windows/ioring.hpp reads it with __has_include). Without it the
  # completion port is the async engine, and an ioring request runs on it.
  if(WIN32)
    include(CheckIncludeFiles)
    check_include_files("windows.h;ioringapi.h" BLAKE3PP_SDK_HAS_IORING LANGUAGE CXX)
    if(BLAKE3PP_SDK_HAS_IORING)
      message(STATUS "blake3pp: Windows I/O - I/O ring and completion port")
    else()
      message(STATUS
        "blake3pp: Windows I/O - <ioringapi.h> not in this SDK, completion "
        "port only")
    endif()
  endif()
endif()
add_library(blake3pp::blake3pp ALIAS blake3pp)

target_compile_features(blake3pp PUBLIC cxx_std_20)
target_include_directories(blake3pp PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_include_directories(blake3pp PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}")

# Version stamp, taken from git at BUILD time (a commit between configures
# still lands in the next build). The custom target reruns every build
# (one ~10 ms git call), but the header moves only when the version string
# changes, so only dispatch.cpp ever recompiles for it.
set(_blake3pp_version_stamp "${CMAKE_CURRENT_BINARY_DIR}/blake3pp_version_stamp.hpp")
add_custom_target(blake3pp_version_stamp
  COMMAND "${CMAKE_COMMAND}"
    -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
    -DOUTPUT_FILE=${_blake3pp_version_stamp}
    -DFALLBACK_VERSION=${PROJECT_VERSION}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GitVersionStamp.cmake"
  BYPRODUCTS "${_blake3pp_version_stamp}"
  COMMENT "Stamping blake3pp version from git")
add_dependencies(blake3pp blake3pp_version_stamp)

# features is PUBLIC: its defines (BLAKE3PP_HAS_STD_SENDERS etc.) and the
# stdexec include path must reach consumers of <blake3pp/parallel.hpp>.
# blake3pp::features carries this build's simd/execution wiring, including
# include paths that point into the hermetic dependency trees. Those are
# meaningful here and meaningless to someone consuming an INSTALLED blake3pp,
# so it is scoped to the build tree. What an installed consumer needs from it
# is the macros its own headers read: the BLAKE3PP_EXECUTION_* one, so
# <blake3pp/parallel.hpp> selects the same provider branch the library was
# compiled against, and BLAKE3PP_MAX_QUEUE_DEPTH, because the geometry
# constants it sets are odr-used by inline functions on both sides of the
# boundary. Both are re-stated on the install interface below.
# Both are wrapped: a STATIC library propagates even PRIVATE dependencies
# into its link interface as $<LINK_ONLY:...>, so an unwrapped warnings
# target would have to join the export set despite carrying nothing but
# compile options for our own sources.
target_link_libraries(blake3pp
  PRIVATE $<BUILD_INTERFACE:blake3pp_warnings>
  PUBLIC $<BUILD_INTERFACE:blake3pp::features>)
string(TOUPPER "${_blake3pp_execution_provider}" _blake3pp_provider_uc)
target_compile_definitions(blake3pp INTERFACE
  $<INSTALL_INTERFACE:BLAKE3PP_EXECUTION_${_blake3pp_provider_uc}=1>)
if(BLAKE3PP_MAX_QUEUE_DEPTH)
  target_compile_definitions(blake3pp INTERFACE
    $<INSTALL_INTERFACE:BLAKE3PP_MAX_QUEUE_DEPTH=${BLAKE3PP_MAX_QUEUE_DEPTH}>)
endif()
target_include_directories(blake3pp PUBLIC
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# Architecture kernel variants: each ISA family's probes, flag lore and
# blake3pp_add_kernel() registrations live in cmake/KernelVariants.cmake,
# one function per family, mirroring the src/dispatch/cpu_detect_*.cpp
# split. All registered variants land in the one binary and runtime
# dispatch picks among them.
include(KernelVariants)
blake3pp_register_kernels()

# The project-wide simd provider of last resort, resolved now that the
# registered kernels say whether anything falls back to it (see
# cmake/StdFeatures.cmake). blake3pp_features is an INTERFACE target, so
# the kernel objects created above still pick up what this adds.
blake3pp_resolve_simd_provider()

blake3pp_target_link_kernels(blake3pp)

# The sizable process-wide parallel scheduler: one definition per program
# (P2079 replaceability), in a target of its own. Under beman the option
# builds beman's own default backend out, so blake3pp::blake3pp links the
# replacement and every program has its one definition; unsized, it runs
# on every core, as beman's own does. Under stdexec it only records the
# size of blake3pp's own process pool, and an executable links it to ask
# for that. See BLAKE3PP_SIZED_PARALLEL_SCHEDULER in cmake/StdFeatures.cmake.
if(_blake3pp_sized_parallel_scheduler)
  if(_blake3pp_execution_provider STREQUAL "std")
    message(FATAL_ERROR "blake3pp: BLAKE3PP_SIZED_PARALLEL_SCHEDULER needs "
      "the stdexec or beman provider; no standard library ships "
      "std::execution yet, so there is no backend to replace")
  endif()
  add_library(blake3pp_parallel_backend STATIC src/execution/parallel_backend.cpp)
  add_library(blake3pp::parallel_backend ALIAS blake3pp_parallel_backend)
  target_link_libraries(blake3pp_parallel_backend
    PUBLIC blake3pp::blake3pp
    PRIVATE $<BUILD_INTERFACE:blake3pp_warnings>)
  # execution/bulk_chunk.hpp, which it shares with the library.
  target_include_directories(blake3pp_parallel_backend PRIVATE src)
  # Linking it is what tells a consumer's code that --threads can be
  # honoured whatever the provider.
  target_compile_definitions(blake3pp_parallel_backend
    INTERFACE BLAKE3PP_HAS_SIZED_SCHEDULER=1)
  # Installed as blake3pp::parallel_backend, the alias's name.
  set_target_properties(blake3pp_parallel_backend PROPERTIES
    EXPORT_NAME parallel_backend)
  if(_blake3pp_execution_provider STREQUAL "beman")
    # beman's headers default the macro to 1, so every compile line that
    # includes them has to say the default backend is built out. The
    # backend carries the definition, and blake3pp links the backend, so
    # it reaches every consumer, the installed ones too.
    target_compile_definitions(blake3pp_parallel_backend
      PUBLIC BEMAN_EXECUTION_WITH_DEFAULT_PARALLEL_SCHEDULER_BACKEND=0)
    target_link_libraries(blake3pp INTERFACE blake3pp_parallel_backend)
  endif()
endif()

# What an executable needs in order to use mimalloc as its allocator,
# expressed as a target rather than a function: the platform answers differ
# only in which properties they set, and when BLAKE3PP_TOOL_MIMALLOC is off
# this simply stays empty and linking it is a no-op. INTERFACE sources are
# what make the Windows case work: they compile once per CONSUMER, which is
# exactly the one-definition-per-program rule new/delete overrides live under.
add_library(blake3pp_tool_allocator INTERFACE)
add_library(blake3pp::tool_allocator ALIAS blake3pp_tool_allocator)

if(BLAKE3PP_TOOL_MIMALLOC)
  # The hermetic mimalloc build's settings.
  #
  # MI_NO_OPT_ARCH: mimalloc's arch tuning passes -march spellings zig's
  # clang rejects (armv8.1 on aarch64), and it force-enables itself on
  # arm64 unless MI_NO_OPT_ARCH is set (priority over MI_OPT_ARCH).
  # MI_INSTALL_TOPLEVEL: install to <prefix>/lib and <prefix>/include
  # instead of versioned subdirs, keeping the installed layout stable for
  # hfc's export discovery.
  set(_mi_toolchain_extension [=[
    set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(MI_NO_OPT_ARCH ON CACHE BOOL "" FORCE)
    set(MI_INSTALL_TOPLEVEL ON CACHE BOOL "" FORCE)
  ]=])
  # A failed operator new must throw std::bad_alloc, which the tools report
  # like any other failure. Compiled as C, mimalloc's operator new cannot
  # throw: it calls the program's new_handler if it finds one and aborts
  # otherwise. Two routes, by toolchain:
  #   * MI_USE_CXX compiles it as C++, where it throws. MSVC and clang-cl
  #     get that from mimalloc itself.
  #   * zig c++ compiles the .c sources as C whatever their LANGUAGE says
  #     (CMake adds -x c++ only under CMP0119, newer than mimalloc's minimum
  #     version), so there mimalloc stays C, built with -fexceptions so an
  #     exception can unwind through it, and tool_startup() installs a
  #     handler that throws. That route needs the standard library's
  #     get_new_handler to replace mimalloc's weak stand-in, which a static
  #     link does and a dynamic one does not; the zig presets link
  #     statically.
  # Every zig toolchain file names its compiler in BLAKE3PP_ZIG_CXX, which
  # holds wherever the wrappers were found: docker/wrappers/zig/ in a
  # checkout, /usr/local/bin in the toolchain image.
  if(DEFINED BLAKE3PP_ZIG_CXX)
    string(APPEND _mi_toolchain_extension "    set(CMAKE_C_FLAGS_INIT \"\${CMAKE_C_FLAGS_INIT} -fexceptions\")\n")
  else()
    string(APPEND _mi_toolchain_extension "    set(MI_USE_CXX ON CACHE BOOL \"\" FORCE)\n")
  endif()
  # zig cc and zig c++ enforce reproducible builds (-Werror,-Wdate-time),
  # and mimalloc stamps __DATE__ into its version banner. Pure cl rejects the GNU flag
  # spelling and has no such warning to silence, so it is skipped there.
  if(NOT (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC"))
    string(APPEND _mi_toolchain_extension "    set(CMAKE_C_FLAGS_INIT \"\${CMAKE_C_FLAGS_INIT} -Wno-date-time\")\n")
    string(APPEND _mi_toolchain_extension "    set(CMAKE_CXX_FLAGS_INIT \"\${CMAKE_CXX_FLAGS_INIT} -Wno-date-time\")\n")
  endif()
  # macOS cannot do wholesale malloc override from a static link: dyld
  # honors __interpose sections only in dylibs, so the active mechanism
  # would be mimalloc's default-malloc-zone swap, and that crashed every
  # tool at load on the macos-15 arm64 runners (mimalloc v3 zone override
  # vs current libmalloc). Build without MI_OVERRIDE there so the zone/
  # interpose machinery does not even exist in the archive; allocation
  # still reaches mimalloc via the operator new/delete route below.
  if(APPLE)
    string(APPEND _mi_toolchain_extension "    set(MI_OVERRIDE OFF CACHE BOOL \"\" FORCE)\n")
  endif()

  FetchContent_Declare(mimalloc
    GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
    GIT_TAG acf2fdd329f9dc2a7ffe3f12a133fe7175e39378) # v3.4.5
  FetchContent_MakeHermetic(mimalloc
    HERMETIC_BUILD_SYSTEM cmake
    HERMETIC_TOOLCHAIN_EXTENSION "${_mi_toolchain_extension}"
    # mimalloc names its install(EXPORT) set plain "mimalloc", so the generated export file is mimalloc.cmake
    HERMETIC_DISCOVER_TARGETS_FILE_PATTERN [[/mimalloc\.cmake$]])
  HermeticFetchContent_MakeAvailableAtBuildTime(mimalloc)

  if(WIN32 OR APPLE)
    # Windows: full malloc override needs the mimalloc-redirect DLL pair
    # next to every exe (their docs: static malloc override is not
    # reliable there). macOS: static override is equally off the table,
    # since dyld ignores __interpose outside dylibs and the malloc-zone
    # swap crashed at load (see the MI_OVERRIDE note above). The reliable
    # static route for C++ programs on both is the global operator
    # new/delete override, which covers effectively all of the tools'
    # allocation traffic while keeping single-file exes.
    # The overriding TU is a tracked source, not a generated one: the
    # operators it defines end up in every shipped executable, and that is
    # worth being greppable, reviewable and visible in a backtrace. It is
    # added per-executable because these are one-per-program definitions.
    target_sources(blake3pp_tool_allocator INTERFACE "${PROJECT_SOURCE_DIR}/tooling/mimalloc_newdelete.cpp")
    target_link_libraries(blake3pp_tool_allocator INTERFACE mimalloc-static)
  else()
    # ELF POSIX: mimalloc's override machinery (the strong malloc/free
    # symbols and operator new/delete replacements) lives in archive
    # members that nothing in the program references. A plain archive
    # link therefore never extracts them (a linker only pulls a member
    # that resolves an undefined symbol) and the override silently does
    # not happen: the binary still initializes mimalloc and looks fine,
    # it just is not the allocator. Force-loading the whole archive is
    # the fix.
    #
    # mimalloc also ships MI_BUILD_OBJECT, a combined mimalloc.o meant for
    # exactly this, and linking that object works equally well. Force-loading
    # is preferred because it needs no second artifact.
    target_link_libraries(blake3pp_tool_allocator INTERFACE
      "$<LINK_LIBRARY:WHOLE_ARCHIVE,mimalloc-static>")
  endif()
endif()

# Under Emscripten the tools, tests and benches are node programs, and
# that is a property of the executable rather than of the target: real
# host files through NODERAWFS, eight workers spawned before main() so
# stdexec's pool never waits on the event loop to create one, and the
# runtime torn down when main() returns (a program with live workers
# otherwise keeps node alive). The browser module (web/) links none of
# this and states its own embedding instead. Empty elsewhere, so the
# link sites need no platform test. Every program also gets
# tooling/vrsave_workaround.cpp, which compiles to nothing except on
# powerpc64 Linux with LLVM's libunwind.
add_library(blake3pp_node_program INTERFACE)
add_library(blake3pp::node_program ALIAS blake3pp_node_program)
if(EMSCRIPTEN)
  target_link_options(blake3pp_node_program INTERFACE
    -sNODERAWFS=1 -sPTHREAD_POOL_SIZE=8 -sEXIT_RUNTIME=1)
endif()
# ppc64 with LLVM's libunwind: restore v20-v31 after a caught exception
# (see the file; it compiles to nothing on every other target).
target_sources(blake3pp_node_program INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/tooling/vrsave_workaround.cpp)

# --- Command-line tooling (CLI tools + benchmarks) ---------------------------
# Everything the executables share, so the two CLI tools and the two
# benchmarks are one kind of program: CLI11 for argument parsing and
# tooling/tool_common.hpp for output and --threads handling.
#
# They also share one extra floor. std::format is a C++20 LIBRARY feature
# that trails the language (libstdc++ ships <format> from GCC 13), and the
# shared header's print shim needs it. Where it is missing, the executables
# are skipped with a notice; the LIBRARY itself keeps its C++20 floor.
include(CheckIncludeFileCXX)
check_include_file_cxx("format" BLAKE3PP_HAS_FORMAT)
if(BLAKE3PP_HAS_FORMAT)
  # CLI11 for argument parsing: robust, pinned.
  FetchContent_Declare(cli11
    GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
    GIT_TAG cbd58a3696887b34c70949aef21a71735a0c2ad5) # v2.7.2
  FetchContent_MakeHermetic(cli11
    HERMETIC_BUILD_SYSTEM cmake
    HERMETIC_TOOLCHAIN_EXTENSION [=[
      # PRECOMPILED: measured 2.4x faster recompiles of main.cpp (32.7s -> 13.4s).
      set(CLI11_PRECOMPILED ON CACHE BOOL "" FORCE)
      set(CLI11_BUILD_TESTS OFF CACHE BOOL "" FORCE)
      set(CLI11_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
      set(CLI11_INSTALL ON CACHE BOOL "" FORCE)
    ]=])
  HermeticFetchContent_MakeAvailableAtBuildTime(cli11)

  add_library(blake3pp_tooling INTERFACE)
  add_library(blake3pp::tooling ALIAS blake3pp_tooling)
  target_include_directories(blake3pp_tooling INTERFACE "${PROJECT_SOURCE_DIR}/tooling")
  target_link_libraries(blake3pp_tooling INTERFACE CLI11::CLI11)
else()
  message(STATUS
    "blake3pp: <format> unavailable on this stdlib - CLI tools and "
    "benchmarks skipped")
endif()

# What a test that starts a pool of its own asks ctest for. The suites and
# the tools under test run on four threads (tests/suite_pool.hpp, the CLI
# smoke tests' --threads 4) where the pool can be bounded: through the sized
# backend, or stdexec's own pool. Elsewhere the provider's pool takes every
# core, and such a test runs alone.
if(TARGET blake3pp_parallel_backend OR _blake3pp_execution_provider STREQUAL "stdexec")
  set(_blake3pp_threaded_test_properties PROCESSORS 4)
else()
  set(_blake3pp_threaded_test_properties RUN_SERIAL TRUE)
endif()

if(BLAKE3PP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(BLAKE3PP_BUILD_BENCH AND BLAKE3PP_HAS_FORMAT)
  add_subdirectory(bench)
endif()

# One directory per example, each with a main() and a README. They also
# run as tests, which keeps them honest about the API they show.
option(BLAKE3PP_BUILD_EXAMPLES "Build the examples in examples/" ${PROJECT_IS_TOP_LEVEL})
if(BLAKE3PP_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# The browser module: the library behind embind as one ES module plus its
# .wasm, the deliverable of the wasm build that is not a node program.
option(BLAKE3PP_BUILD_WEB "Build the browser module (Emscripten only)" ${PROJECT_IS_TOP_LEVEL})
if(BLAKE3PP_BUILD_WEB AND EMSCRIPTEN)
  add_subdirectory(web)
endif()

option(BLAKE3PP_BUILD_CLI "Build the blake3ppsum utility" ${PROJECT_IS_TOP_LEVEL})
# The fault tests in cli/ drive the pipe instruments in bench/pipe/. Those
# are standalone, and bench/ adds them only when the benchmarks are on, so
# with the benchmarks off they are added here for the tests instead. Not
# under Emscripten, for the reason bench/CMakeLists.txt gives.
if(BLAKE3PP_BUILD_TESTS AND BLAKE3PP_BUILD_CLI AND BLAKE3PP_HAS_FORMAT
   AND BLAKE3PP_WITH_IO AND NOT BLAKE3PP_BUILD_BENCH AND NOT EMSCRIPTEN)
  add_subdirectory(bench/pipe bench/pipe)
endif()

# Both tools are file tools (hash_file, the direct-I/O writer): without
# the I/O layer there is nothing for them to be.
if(BLAKE3PP_BUILD_CLI AND BLAKE3PP_HAS_FORMAT AND BLAKE3PP_WITH_IO)
  add_subdirectory(cli)
endif()

# --- Install / export --------------------------------------------------------
# Only the library and its public headers ship. The kernels are OBJECT
# libraries already folded into the archive ($<TARGET_OBJECTS:>), the tools
# are development artifacts, and blake3pp::features/warnings describe THIS
# build rather than the installed one.
option(BLAKE3PP_INSTALL "Generate blake3pp install and export rules" ${PROJECT_IS_TOP_LEVEL})
if(BLAKE3PP_INSTALL)
  include(CMakePackageConfigHelpers)

  set(_blake3pp_installed_targets blake3pp)
  if(TARGET blake3pp_parallel_backend)
    list(APPEND _blake3pp_installed_targets blake3pp_parallel_backend)
  endif()
  install(TARGETS ${_blake3pp_installed_targets}
    EXPORT blake3ppTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/blake3pp"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

  set(_blake3pp_cmakedir "${CMAKE_INSTALL_LIBDIR}/cmake/blake3pp")
  install(EXPORT blake3ppTargets
    FILE blake3ppTargets.cmake
    NAMESPACE blake3pp::
    DESTINATION "${_blake3pp_cmakedir}")

  configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/blake3ppConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/blake3ppConfig.cmake"
    INSTALL_DESTINATION "${_blake3pp_cmakedir}")
  # The ABI is settled by the compiler and standard library, not by our
  # version, so SameMajorVersion is the honest compatibility claim.
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/blake3ppConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)
  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/blake3ppConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/blake3ppConfigVersion.cmake"
    DESTINATION "${_blake3pp_cmakedir}")
endif()
