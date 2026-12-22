# peekaboo_core: WinUAE built as Peekaboo's emulator core library.
#
# Upstream's CMakeLists.txt (one level up) builds the Unix application. We include it, with the
# host integrations Peekaboo provides itself switched off, and link upstream's own object
# libraries (winuae_core, winuae_86box, winuae_86box_video) into a shared library. So upstream
# decides which files make the core, with which feature macros and per-file settings; a file or
# feature it adds arrives with the merge of a release tag, not with an edit here.
#
# What this file changes on upstream's targets, and nothing else:
#  - winuae_core loses the od-unix files od-peekaboo replaces (the headless video backend always;
#    on Windows also the POSIX-only ones);
#  - on Windows, every upstream target gets the MinGW compat settings (below);
#  - main.cpp's main() is compiled out (od-peekaboo runs real_main() on its own thread).
#
# Built from Peekaboo's tree (add_subdirectory) or on its own:
#   cmake -S peekaboo -B <build> -G Ninja [-DPEEKABOO_CORE_API_DIR=<peekaboo>/src/core/coreapi]
cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(peekaboo_core LANGUAGES C CXX)
endif()

get_filename_component(WINUAE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# The API header is Peekaboo's (src/core/coreapi). peekaboo/include holds a copy for building
# the core on its own (CI); Peekaboo's build passes its own directory, and checks the two match.
set(PEEKABOO_CORE_API_DIR "${CMAKE_CURRENT_LIST_DIR}/include" CACHE PATH
    "Directory holding peekaboo_core.h (Peekaboo's src/core/coreapi)")
if(NOT EXISTS "${PEEKABOO_CORE_API_DIR}/peekaboo_core.h")
    message(FATAL_ERROR "peekaboo_core: no peekaboo_core.h in PEEKABOO_CORE_API_DIR "
                        "(${PEEKABOO_CORE_API_DIR})")
endif()

# --- Upstream's switches ------------------------------------------------------------------------
# Off: what Peekaboo does itself (front end, video, audio, input, capture), what pulls in a
# library Peekaboo doesn't ship, and, for phase 0, what isn't needed to boot an A500.
set(PEEKABOO_UPSTREAM_OFF
    BUILD_EXECUTABLE WITH_SDL3 WITH_QT_UI WITH_INTEGRATED_QT_UI WITH_OPENGL_SHADER_PIPELINE
    WITH_AVIOUTPUT WITH_VIDEOGRAB WITH_FFMPEG WITH_SAMPLER
    WITH_JIT WITH_X86_DYNAREC WITH_PPC_QEMU BUILD_QEMU_UAE_PLUGIN WITH_LUA
    BUILD_FLOPPYBRIDGE_PLUGIN BUNDLE_DRIVE_SOUNDS
    # Phase 1 turns these back on, one at a time, each with its Windows side.
    WITH_UAENET_PCAP WITH_MIDI WITH_MIDIEMU WITH_LIBMPEG2
    WITH_NATIVE_HARDDRIVES WITH_NATIVE_CD WITH_NATIVE_SCSI WITH_UAESERIAL WITH_UAENATIVE
    WITH_FLOPPYBRIDGE WITH_PRINTER_EMULATION WITH_PROWIZARD
)
# On (the finishing run's part E1): WITH_CHD, MAME's CHD for CD images and hard files, where
# libFLAC is found: upstream's CHD codecs need it, through pkg-config (on Windows vcpkg's libflac
# and pkgconf, with PKG_CONFIG_EXECUTABLE naming that pkgconf.exe). Without it the core is built
# without CHD and the configure step says so.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(PEEKABOO_FLAC QUIET flac)
endif()
if(NOT PEEKABOO_FLAC_FOUND)
    message(STATUS "peekaboo_core: no libFLAC through pkg-config; CHD images are off")
    list(APPEND PEEKABOO_UPSTREAM_OFF WITH_CHD)
endif()
# WITH_FLOPPYBRIDGE stays off here, where it means upstream's floppybridge_lib.cpp, which loads
# FloppyBridge.dll: the live drives are on, with the drivers compiled in, built below.
# WITH_LIBMPEG2 stays off here, where it means upstream's pkg-config probe: the CD32 FMV module's
# MPEG decode is on, from the libmpeg2 0.5.1 in od-peekaboo/deps (PuAE's copy, plain C with
# every acceleration off), built below.
# On (phase 2 part E, Q8 #6): WITH_CAPS, IPF images through SPS's CAPSImg library, which
# od-win32/caps/caps_win32.cpp loads when the first one goes in. Without the library
# media_insert refuses an IPF and names it (od-peekaboo/media.cpp).
# On (the finishing run's part E3): the network. WITH_SLIRP, the A2065 on WinUAE's user-mode NAT
# (its Winsock paths on Windows); WITH_SANA2, uaenet.device in the boot ROM on the same NAT;
# WITH_BSDSOCKET, bsdsocket.library through the host's stack: od-unix/bsdsock_unix.cpp on Unix,
# od-peekaboo/win32/bsdsock.cpp (WinUAE's own Winsock layer) on Windows. WITH_UAENET_PCAP stays
# off (libpcap). A networked machine is not reproducible: the NAT's thread and the host's network
# set its timing.
# On: the archivers (zip, 7z, lha, lzx, dms, warp) - extract_archive's (od-peekaboo/services.cpp)
# and zfile's, which opens archived and packed disk images with them. 7z needs the LZMA SDK,
# which upstream fetches (WINUAE_LZMA_SDK_FETCH, a pinned SHA-256) into the build directory.
set(WINUAE_UNIX_WITH_ARCHIVES ON)
foreach(opt IN LISTS PEEKABOO_UPSTREAM_OFF)
    set(WINUAE_UNIX_${opt} OFF)
endforeach()
foreach(fetch IN ITEMS FREETYPE_FETCH LUA_FETCH QEMU_UAE_BUILDER_FETCH FLOPPYBRIDGE_FETCH
                       DRIVE_SOUNDS_FETCH)
    set(WINUAE_${fetch} OFF)
endforeach()
set(BUILD_TESTING OFF)
# Upstream finds its libraries (ZLIB, PNG) in its own directory; the library is linked in ours.
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)

add_subdirectory("${WINUAE_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/upstream" EXCLUDE_FROM_ALL)

set(upstream_objects winuae_core)
foreach(lib IN ITEMS winuae_86box winuae_86box_video)
    if(TARGET ${lib})
        list(APPEND upstream_objects ${lib})
    endif()
endforeach()

# --- Files od-peekaboo replaces -----------------------------------------------------------------
# Front-end concerns a library inside the host's process must not have, on every platform.
set(PEEKABOO_REPLACED
    od-unix/video_null.cpp      # od-peekaboo/video.cpp: frames go to get_frame()
    od-unix/sound.cpp           # od-peekaboo/sound.cpp: samples go to read_audio(), kept in turbo
    od-unix/logging.cpp         # od-peekaboo/logging.cpp: the log goes to PkcHost::log, no console
    od-unix/support.cpp         # od-peekaboo/support.cpp: no signal handlers, quit comes from the host
    od-unix/screenshot.cpp      # od-peekaboo/screenshot.cpp: pictures come from get_frame(); no PIC0
    od-unix/clipboard.cpp       # od-peekaboo/clipboard.cpp: the host's clipboard is the API, not the desktop's
    od-unix/parallel.cpp        # od-peekaboo/hostio.cpp: the printer is a file the host names, never a command
    # od-peekaboo/stops.cpp is the remote debugger's seam (gdb_server.h): the API is its client
    gdb_monitor.cpp
    gdb_protocol.cpp
    gdb_server.cpp
    od-generic/gdb_transport.cpp
    gdb_target.cpp
)
if(WIN32)
    # POSIX-only od-unix files; od-peekaboo/win32 has their Windows versions.
    list(APPEND PEEKABOO_REPLACED
        od-unix/serial.cpp          # od-peekaboo/win32/serial.cpp (termios, POSIX sockets)
        od-unix/serial_helpers.cpp
        od-unix/path_expand.cpp     # od-peekaboo/win32/path_expand.cpp (drive letters, UNC)
        od-unix/bsdsock_unix.cpp    # od-peekaboo/win32/bsdsock.cpp (Winsock; POSIX pipes and poll)
        od-unix/threading.cpp       # od-peekaboo/win32/threading.cpp (semaphores without a system call a post)
    )
endif()

get_target_property(core_sources winuae_core SOURCES)
set(kept_sources)
foreach(src IN LISTS core_sources)
    set(path "${src}")
    if(path MATCHES "^\\$<\\$<BOOL:[^>]*>:(.*)>$")
        set(path "${CMAKE_MATCH_1}")
    endif()
    if(path IN_LIST PEEKABOO_REPLACED)
        continue()
    endif()
    list(APPEND kept_sources "${src}")
endforeach()
set_property(TARGET winuae_core PROPERTY SOURCES ${kept_sources})

# --- Settings on upstream's targets -------------------------------------------------------------
foreach(lib IN LISTS upstream_objects)
    set_property(TARGET ${lib} PROPERTY POSITION_INDEPENDENT_CODE ON)
    set_property(TARGET ${lib} PROPERTY C_VISIBILITY_PRESET hidden)
    set_property(TARGET ${lib} PROPERTY CXX_VISIBILITY_PRESET hidden)
endforeach()
target_compile_definitions(winuae_core PRIVATE
    NO_MAIN_IN_MAIN_C=1   # main.cpp's main(); od-peekaboo starts real_main() on its own thread
    PEEKABOO_CORE=1
)
# Each hook in an upstream file is one PEEKABOO_HOOK(...) line; the header comes in by itself.
target_compile_options(winuae_core PRIVATE
    "SHELL:-include \"${WINUAE_ROOT}/od-peekaboo/peekaboo_hooks.h\"")
# 86Box's glue keeps two values per thread, and its arm64 Voodoo code generator one: with
# PEEKABOO_CORE they are in od-peekaboo/peekaboo_threads.h's block instead, so the core has no
# thread-local and the system can unload it (2.0.9).
# winuae_core has the header through peekaboo_hooks.h.
foreach(lib IN ITEMS winuae_86box winuae_86box_video)
    if(TARGET ${lib})
        target_compile_definitions(${lib} PRIVATE PEEKABOO_CORE=1)
        target_compile_options(${lib} PRIVATE
            "SHELL:-include \"${WINUAE_ROOT}/od-peekaboo/peekaboo_threads.h\"")
    endif()
endforeach()

# MinGW. Upstream's portable path is written for macOS and Linux; these let it build for Windows
# with as few changes to upstream files as possible (each one is listed in od-peekaboo/README.md).
set(peekaboo_win32_definitions
    _POSIX_THREAD_SAFE_FUNCTIONS=1   # localtime_r / gmtime_r in mingw-w64's <time.h>
    WIN32_LEAN_AND_MEAN=1
    NOMINMAX=1
)
if(WIN32)
    foreach(lib IN LISTS upstream_objects)
        # POSIX headers od-unix includes that MinGW doesn't ship, each mapped onto Windows.
        target_include_directories(${lib} BEFORE PRIVATE "${WINUAE_ROOT}/od-peekaboo/compat/win32")
        # MinGW predefines WIN32 as well as _WIN32. Upstream's shared headers test WIN32 to mean
        # "the od-win32 application" (include/picasso96.h, expansion.cpp) and _WIN32 to mean "the
        # Windows API is there" (vm.cpp, gdb_transport, slirp, floppybridge). We are the second
        # and not the first. (compat/win32/arpa/inet.h also undefines the one minwindef.h makes.)
        target_compile_options(${lib} PRIVATE -UWIN32)
        target_compile_definitions(${lib} PRIVATE ${peekaboo_win32_definitions})
        # POSIX calls MinGW lacks (pread, realpath, sysconf, timegm, ...): od-peekaboo/win32/posix.cpp.
        target_compile_options(${lib} PRIVATE
            "SHELL:-include \"${WINUAE_ROOT}/od-peekaboo/compat/win32/peekaboo_posix.h\"")
    endforeach()
endif()

# --- The library --------------------------------------------------------------------------------
set(od_peekaboo_sources
    "${WINUAE_ROOT}/od-peekaboo/affinity.cpp"
    "${WINUAE_ROOT}/od-peekaboo/api.cpp"
    "${WINUAE_ROOT}/od-peekaboo/clipboard.cpp"
    "${WINUAE_ROOT}/od-peekaboo/cpuwait.cpp"
    "${WINUAE_ROOT}/od-peekaboo/debugger.cpp"
    "${WINUAE_ROOT}/od-peekaboo/driveclick.cpp"
    "${WINUAE_ROOT}/od-peekaboo/threads.cpp"
    "${WINUAE_ROOT}/od-peekaboo/disklog.cpp"
    "${WINUAE_ROOT}/od-peekaboo/smc.cpp"
    "${WINUAE_ROOT}/od-peekaboo/rev.cpp"
    "${WINUAE_ROOT}/od-peekaboo/guestdbg.cpp"
    "${WINUAE_ROOT}/od-peekaboo/fault.cpp"
    "${WINUAE_ROOT}/od-peekaboo/paula.cpp"
    "${WINUAE_ROOT}/od-peekaboo/bartman.cpp"
    "${WINUAE_ROOT}/od-peekaboo/blocks.cpp"
    "${WINUAE_ROOT}/od-peekaboo/blitvis.cpp"
    "${WINUAE_ROOT}/od-peekaboo/bridge.cpp"
    "${WINUAE_ROOT}/od-peekaboo/fixedrtc.cpp"
    "${WINUAE_ROOT}/od-peekaboo/rtg.cpp"
    "${WINUAE_ROOT}/od-peekaboo/chipset.cpp"
    "${WINUAE_ROOT}/od-peekaboo/cdtrace.cpp"
    "${WINUAE_ROOT}/od-peekaboo/cputest.cpp"
    "${WINUAE_ROOT}/od-peekaboo/chipcheck.cpp"
    "${WINUAE_ROOT}/od-peekaboo/dma.cpp"
    "${WINUAE_ROOT}/od-peekaboo/hostio.cpp"
    "${WINUAE_ROOT}/od-peekaboo/index.cpp"
    "${WINUAE_ROOT}/od-peekaboo/palvis.cpp"
    "${WINUAE_ROOT}/od-peekaboo/events.cpp"
    "${WINUAE_ROOT}/od-peekaboo/stops.cpp"
    "${WINUAE_ROOT}/od-peekaboo/inspect.cpp"
    "${WINUAE_ROOT}/od-peekaboo/logging.cpp"
    "${WINUAE_ROOT}/od-peekaboo/media.cpp"
    "${WINUAE_ROOT}/od-peekaboo/picture.cpp"
    "${WINUAE_ROOT}/od-peekaboo/screenshot.cpp"
    "${WINUAE_ROOT}/od-peekaboo/services.cpp"
    "${WINUAE_ROOT}/od-peekaboo/state.cpp"
    "${WINUAE_ROOT}/od-peekaboo/sound.cpp"
    "${WINUAE_ROOT}/od-peekaboo/support.cpp"
    "${WINUAE_ROOT}/od-peekaboo/upstream_gaps.cpp"
    "${WINUAE_ROOT}/od-peekaboo/video.cpp"
)
if(WIN32)
    list(APPEND od_peekaboo_sources
        "${WINUAE_ROOT}/od-peekaboo/win32/path_expand.cpp"
        "${WINUAE_ROOT}/od-peekaboo/win32/posix.cpp"
        "${WINUAE_ROOT}/od-peekaboo/win32/serial.cpp"
        "${WINUAE_ROOT}/od-peekaboo/win32/bsdsock.cpp"
        "${WINUAE_ROOT}/od-peekaboo/win32/threading.cpp"
    )
endif()

set(object_files)
foreach(lib IN LISTS upstream_objects)
    list(APPEND object_files $<TARGET_OBJECTS:${lib}>)
endforeach()

# The version string's git part, rewritten at every build when it changes (version.cmake).
set(peekaboo_version_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_target(peekaboo_version
    COMMAND "${CMAKE_COMMAND}" -DWINUAE_ROOT=${WINUAE_ROOT}
            -DOUT=${peekaboo_version_dir}/peekaboo_version.h
            -P "${CMAKE_CURRENT_LIST_DIR}/version.cmake"
    BYPRODUCTS "${peekaboo_version_dir}/peekaboo_version.h"
    COMMENT "peekaboo_core: the version's git part"
    VERBATIM)

# WinUAE's A500 drive sounds, built into the library (od-peekaboo/driveclick.cpp): upstream's
# od-unix reads them from od-win32/resources/ by path, which a packaged Peekaboo doesn't have.
# Written at configure time, and only when the bytes change.
set(_drive_samples_text "")
foreach(_sample drive_click drive_spin drive_spinnd drive_startup drive_snatch)
    set(_wav "${WINUAE_ROOT}/od-win32/resources/${_sample}.wav")
    file(READ "${_wav}" _hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
    string(APPEND _drive_samples_text "static const unsigned char k_${_sample}[] = {${_bytes}};\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_wav}")
endforeach()
file(CONFIGURE OUTPUT "${peekaboo_version_dir}/peekaboo_drive_samples.inc"
     CONTENT "${_drive_samples_text}" @ONLY)

add_library(peekaboo_core SHARED ${od_peekaboo_sources} ${object_files})
add_dependencies(peekaboo_core peekaboo_version)
# The compiler's depfile names the header by its absolute path, which Ninja doesn't match to the
# byproduct above: without this, the build that rewrites it doesn't recompile api.cpp, and the
# core reports the last commit until the next build.
set_source_files_properties("${WINUAE_ROOT}/od-peekaboo/api.cpp" PROPERTIES
    OBJECT_DEPENDS "${peekaboo_version_dir}/peekaboo_version.h")
set_target_properties(peekaboo_core PROPERTIES
    OUTPUT_NAME peekaboo_core
    PREFIX ""
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
)

# od-peekaboo is compiled with the core's own feature macros and include path.
get_target_property(core_includes winuae_core INCLUDE_DIRECTORIES)
target_link_libraries(peekaboo_core PRIVATE winuae_unix_core_defs)
target_include_directories(peekaboo_core PRIVATE
    "${WINUAE_ROOT}/od-peekaboo" "${PEEKABOO_CORE_API_DIR}" "${peekaboo_version_dir}"
    ${core_includes})
target_compile_definitions(peekaboo_core PRIVATE PEEKABOO_CORE=1 PKC_BUILDING_CORE=1)
if(WIN32)
    target_include_directories(peekaboo_core BEFORE PRIVATE "${WINUAE_ROOT}/od-peekaboo/compat/win32")
    target_compile_options(peekaboo_core PRIVATE -UWIN32)
    target_compile_definitions(peekaboo_core PRIVATE ${peekaboo_win32_definitions})
    # iphlpapi: SLIRP's DNS servers and bsdsocket's interfaces; gdi32: bsdsock.cpp's window.
    target_link_libraries(peekaboo_core PRIVATE ws2_32 winmm shell32 iphlpapi gdi32)
endif()

# Libraries upstream links its executable with, for the features left on, and where they are.
get_directory_property(upstream_libraries DIRECTORY "${WINUAE_ROOT}"
    DEFINITION WINUAE_UNIX_EXTRA_LIBRARIES)
get_directory_property(upstream_library_dirs DIRECTORY "${WINUAE_ROOT}"
    DEFINITION WINUAE_UNIX_EXTRA_LIBRARY_DIRS)
find_package(Threads REQUIRED)
target_link_directories(peekaboo_core PRIVATE ${upstream_library_dirs})
target_link_libraries(peekaboo_core PRIVATE ZLIB::ZLIB Threads::Threads ${upstream_libraries})

# The CD32 FMV module's MPEG decode (cd32_fmv.cpp under WITH_LIBMPEG2): libmpeg2 and its RGB
# convert, as upstream defines it when its probe finds the library.
set(peekaboo_libmpeg2 "${WINUAE_ROOT}/od-peekaboo/deps/libmpeg2")
add_library(peekaboo_libmpeg2 STATIC
    "${peekaboo_libmpeg2}/src/alloc.c"
    "${peekaboo_libmpeg2}/src/cpu_accel.c"
    "${peekaboo_libmpeg2}/src/cpu_state.c"
    "${peekaboo_libmpeg2}/src/decode.c"
    "${peekaboo_libmpeg2}/src/header.c"
    "${peekaboo_libmpeg2}/src/idct.c"
    "${peekaboo_libmpeg2}/src/motion_comp.c"
    "${peekaboo_libmpeg2}/src/slice.c"
    "${peekaboo_libmpeg2}/src/convert/rgb.c"
)
target_include_directories(peekaboo_libmpeg2
    PRIVATE "${peekaboo_libmpeg2}/src"
    PUBLIC "${peekaboo_libmpeg2}/include")
set_target_properties(peekaboo_libmpeg2 PROPERTIES
    POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_compile_definitions(winuae_unix_core_defs INTERFACE WITH_LIBMPEG2=1)
target_include_directories(winuae_core PRIVATE "${peekaboo_libmpeg2}/include")
target_link_libraries(peekaboo_core PRIVATE peekaboo_libmpeg2)

# The live drives (FloppyBridge; the finishing run's part E4): the drivers compiled in, from
# od-peekaboo/deps/floppybridge (PuAE's set: DrawBridge, Greaseweazle, SuperCard Pro and the XCopy
# drivers), and od-peekaboo/floppybridge_lib.cpp, PuAE's static factory over them, for upstream's
# floppybridge_lib.cpp, which loads FloppyBridge.dll. disk.cpp's FLOPPYBRIDGE code is upstream's.
# The drivers are built as PuAE builds them: plain MinGW on Windows (they test WIN32 for the
# Windows API), not with the settings WinUAE's own files need.
set(peekaboo_floppybridge "${WINUAE_ROOT}/od-peekaboo/deps/floppybridge")
add_library(peekaboo_floppybridge STATIC
    "${peekaboo_floppybridge}/AdmXCopyBridge.cpp"
    "${peekaboo_floppybridge}/AdmXCopyBufferedBridge.cpp"
    "${peekaboo_floppybridge}/ArduinoFloppyBridge.cpp"
    "${peekaboo_floppybridge}/ArduinoInterface.cpp"
    "${peekaboo_floppybridge}/CommonBridgeTemplate.cpp"
    "${peekaboo_floppybridge}/GreaseWeazleBridge.cpp"
    "${peekaboo_floppybridge}/GreaseWeazleInterface.cpp"
    "${peekaboo_floppybridge}/RotationExtractor.cpp"
    "${peekaboo_floppybridge}/SerialIO.cpp"
    "${peekaboo_floppybridge}/SuperCardProBridge.cpp"
    "${peekaboo_floppybridge}/SuperCardProInterface.cpp"
    "${peekaboo_floppybridge}/XCopyLink.cpp"
    "${peekaboo_floppybridge}/ftdi.cpp"
    "${peekaboo_floppybridge}/pll.cpp"
    "${WINUAE_ROOT}/od-peekaboo/floppybridge_lib.cpp"
)
# floppybridge_abstract.h and floppybridge_lib.h are upstream's (floppybridge/), with the four
# methods the drivers' 2024 interface has.
target_include_directories(peekaboo_floppybridge PRIVATE
    "${peekaboo_floppybridge}" "${WINUAE_ROOT}/floppybridge")
set_target_properties(peekaboo_floppybridge PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
target_compile_definitions(winuae_unix_core_defs INTERFACE FLOPPYBRIDGE=1)
target_link_libraries(peekaboo_core PRIVATE peekaboo_floppybridge)
if(WIN32)
    # setupapi: SerialIO's port list; uuid: its GUID_DEVINTERFACE_COMPORT; ws2_32: SuperCard Pro.
    target_link_libraries(peekaboo_core PRIVATE setupapi uuid ws2_32)
endif()
if(WIN32)
    # One DLL with no MinGW runtime DLLs beside it. Only PKC_EXPORT (dllexport) is exported.
    target_link_options(peekaboo_core PRIVATE -static -static-libgcc -static-libstdc++)
elseif(APPLE)
    target_link_options(peekaboo_core PRIVATE
        "LINKER:-exported_symbols_list,${CMAKE_CURRENT_LIST_DIR}/peekaboo_core.exports")
else()
    # An exported symbol could be bound to the host's own copy of the same name.
    target_link_options(peekaboo_core PRIVATE
        "LINKER:--version-script=${CMAKE_CURRENT_LIST_DIR}/peekaboo_core.map")
    set_property(TARGET peekaboo_core APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_LIST_DIR}/peekaboo_core.map")
endif()

# --- pkc_run: drives the library through PkcApi (phase 0's measuring stick) ---------------------
option(PEEKABOO_CORE_BUILD_DRIVER "Build pkc_run" ON)
if(PEEKABOO_CORE_BUILD_DRIVER)
    add_executable(pkc_run "${CMAKE_CURRENT_LIST_DIR}/tools/pkc_run.cpp")
    set_target_properties(pkc_run PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_include_directories(pkc_run PRIVATE "${PEEKABOO_CORE_API_DIR}")
    target_link_libraries(pkc_run PRIVATE ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_options(pkc_run PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
    add_dependencies(pkc_run peekaboo_core)
endif()
