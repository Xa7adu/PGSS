#===============================================================================
# CMakeLists.txt -- the PGSS (Python Game Sprite System) engine.
#
# The tree is built out of source ("cmake -B build && cmake --build build").
#
# Where the dependencies come from
# -------------------------------
#   scripts/setup_deps.sh    .venv/          cmake + ninja (+ glslangValidator
#                            deps/usr/       from debs unpacked with dpkg -x,
#                                            so no root is needed: GLFW, GLM,
#                                            OpenAL/FFmpeg headers, ...)
#   scripts/setup_python.sh  deps/python/    the minimal CPython 3.14 runtime
#                                            that runs the game scripts.
#
# `source deps/env.sh` exports PATH / PKG_CONFIG_PATH / CMAKE_PREFIX_PATH for
# them; the block below also points CMake straight at ./deps so that a plain
# `cmake -B build` works even when env.sh was not sourced.
#===============================================================================
cmake_minimum_required(VERSION 3.16)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR})

set(PROJECT1_ROOT "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(DEPS_PREFIX "${PROJECT1_ROOT}/deps" ABSOLUTE)

if(EXISTS "${DEPS_PREFIX}/usr")
    list(APPEND CMAKE_PREFIX_PATH "${DEPS_PREFIX}/usr" "${DEPS_PREFIX}/python")
    # glslangValidator + spirv-tools live in the unpacked deb prefix.
    list(APPEND CMAKE_PROGRAM_PATH "${DEPS_PREFIX}/usr/bin")
    list(APPEND CMAKE_LIBRARY_PATH  "${DEPS_PREFIX}/usr/lib")

    # pkg_check_modules() only honours PKG_CONFIG_PATH (not CMAKE_PREFIX_PATH), so
    # put our prefixes first: the .pc files of the unpacked Debian packages and the
    # embedded CPython 3.14 must be found before the system's Python 3.13.
    set(ENV{PKG_CONFIG_PATH}
        "${DEPS_PREFIX}/python/lib/pkgconfig:${DEPS_PREFIX}/usr/lib:$ENV{PKG_CONFIG_PATH}")
    file(GLOB DEPS_PKGCONFIG_DIRS CONFIGURE_DEPENDS "${DEPS_PREFIX}/usr/lib/*/pkgconfig")
    foreach(dir ${DEPS_PKGCONFIG_DIRS})
        if(IS_DIRECTORY "${dir}")
            set(ENV{PKG_CONFIG_PATH} "${dir}:$ENV{PKG_CONFIG_PATH}")
        endif()
    endforeach()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "-- Using Debug build")
else()
    message(STATUS "-- Using Release build")
    add_compile_definitions("NDEBUG")
endif()

project(Project1 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Keep the RPATH of the build tree pointing at our private prefixes, so that
# ./build/Project1 runs without having to source deps/env.sh first.
set(CMAKE_BUILD_WITH_INSTALL_RPATH OFF)
foreach(rpath_dir "${DEPS_PREFIX}/usr/lib" "${DEPS_PREFIX}/usr/lib/x86_64-linux-gnu" "${DEPS_PREFIX}/python/lib")
    if(EXISTS "${rpath_dir}")
        list(APPEND PROJECT1_RPATHS "${rpath_dir}")
    endif()
endforeach()
if(PROJECT1_RPATHS)
    set(CMAKE_BUILD_RPATH "${PROJECT1_RPATHS}")
    set(CMAKE_INSTALL_RPATH "${PROJECT1_RPATHS}")
endif()

include(glsl-shaders)

# ----------------------------------------------------------------------------
# Third party libraries
# ----------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
find_package(Vulkan REQUIRED)             # Vulkan-1 loader + vulkan_raii.hpp
find_package(glfw3 3.4 REQUIRED)          # window + X11 surface
find_package(glm REQUIRED)                # math, header only
find_package(Freetype REQUIRED)           # font rendering

# OpenAL and FFmpeg ship no CMake config in our prefix, so ask pkg-config.
pkg_check_modules(OPENAL REQUIRED IMPORTED_TARGET openal)
pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET
    libavformat
    libavcodec
    libswresample
    libswscale
    libavutil
)
# libpng: Util.cpp writes the screenshots, and nothing else pulls it in.
pkg_check_modules(LIBPNG REQUIRED IMPORTED_TARGET libpng)

# The embedded interpreter.  Ask for the *versioned* .pc file on purpose: the
# system also has a python3-embed.pc (3.13), and the engine is built against the
# minimal 3.14 runtime that scripts/setup_python.sh installed into deps/python.
pkg_check_modules(PYTHON_EMBED REQUIRED IMPORTED_TARGET python-3.14-embed)

# The .pc files that come with the unpacked Debian packages still describe the
# *system* prefix (/usr/include, /usr/lib/<multiarch>), but the headers were
# unpacked into ./deps/usr and only the linker names (libfoo.so) live there -
# the versioned objects are taken from the system.  Patch the imported targets so
# that CMake looks where the files really are.
if(EXISTS "${DEPS_PREFIX}/usr")
    file(GLOB DEPS_MULTIARCH_DIRS CONFIGURE_DEPENDS "${DEPS_PREFIX}/usr/lib/*-linux-gnu")
    foreach(dir ${DEPS_MULTIARCH_DIRS})
        if(IS_DIRECTORY "${dir}")
            list(APPEND DEPS_LINK_DIRS "${dir}")
        endif()
    endforeach()
    if(EXISTS "${DEPS_PREFIX}/usr/include/AL")
        # openal.pc asks for -I/usr/include/AL, which does not exist here.
        set_target_properties(PkgConfig::OPENAL PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${DEPS_PREFIX}/usr/include")
    endif()
    if(DEPS_LINK_DIRS)
        set_property(TARGET PkgConfig::OPENAL PkgConfig::LIBAV APPEND PROPERTY
                     INTERFACE_LINK_DIRECTORIES ${DEPS_LINK_DIRS})
    endif()
endif()

# GLM is header only; Debian's glmConfig.cmake calls the interface target
# glm::glm, upstream's calls it glm::glm-header-only.  Accept whichever exists.
if(TARGET glm::glm-header-only)
    set(PROJECT1_GLM_TARGET glm::glm-header-only)
else()
    set(PROJECT1_GLM_TARGET glm::glm)
endif()

# ----------------------------------------------------------------------------
# The engine executable
# ----------------------------------------------------------------------------
#  PGSSPlayer.cpp   - entry point: embeds CPython, imports a game script,
#                     drives the frame loop.
#  PGSS.cpp         - the "PGSS" extension module the scripts import.
#  VKGraphics.cpp   - the Vulkan backend: the two sprite classes and the two
#                     rendering pipelines (see src/VKGraphics.hpp).
#  GLTF.cpp         - the glTF 2.0 (.gltf/.glb) reader the 3D sprites load
#                     their models through (src/GLTF.hpp).
#  Bitmap/FTCache/FFCache/ALAudio/Movie/Util - the media side of the engine.
#
#  src/VKGraphicsImpl.cpp is *not* built: it is the original Vulkan "hello
#  triangle" prototype that predates VKGraphics.cpp and has its own main().
#  It is kept in the tree as a reference for the original author's API style.
add_executable(Project1
    src/PGSSPlayer.cpp
    src/PGSS.cpp
    src/VKGraphics.cpp
    src/GLTF.cpp
    src/Movie.cpp
    src/Bitmap.cpp
    src/FTCache.cpp
    src/FFCache.cpp
    src/ALAudio.cpp
    src/Util.cpp
)

set_property(TARGET Project1 PROPERTY CXX_STANDARD 17)

# Compile the GLSL sources of both pipeline families into SPIR-V next to their
# sources (shaders/*.spv); the engine loads them from there at start-up.
target_glsl_shaders(Project1
       PRIVATE "${PROJECT1_ROOT}/shaders/sprite.vert" "${PROJECT1_ROOT}/shaders/sprite.frag"
       COMPILE_OPTIONS --target-env vulkan1.2)

target_include_directories(Project1 PRIVATE ${Vulkan_INCLUDE_DIRS})
target_include_directories(Project1 PRIVATE ${PYTHON_EMBED_INCLUDE_DIRS})
if(EXISTS "${DEPS_PREFIX}/usr/include")
    target_include_directories(Project1 PRIVATE "${DEPS_PREFIX}/usr/include")
    # Debian puts some development headers in an architecture specific include
    # directory (libavcodec/*.h live in usr/include/x86_64-linux-gnu here), so add
    # every such directory of the prefix too.
    file(GLOB DEPS_MULTIARCH_INCLUDEDIRS CONFIGURE_DEPENDS "${DEPS_PREFIX}/usr/include/*-linux-gnu")
    foreach(dir ${DEPS_MULTIARCH_INCLUDEDIRS})
        if(IS_DIRECTORY "${dir}")
            target_include_directories(Project1 PRIVATE "${dir}")
        endif()
    endforeach()
endif()

target_link_libraries(Project1 PRIVATE
    ${Vulkan_LIBRARIES}
    glfw
    ${PROJECT1_GLM_TARGET}
    Freetype::Freetype
    PkgConfig::OPENAL
    PkgConfig::LIBAV
    PkgConfig::LIBPNG
    PkgConfig::PYTHON_EMBED
)
target_compile_options(Project1 PRIVATE ${PYTHON_EMBED_CFLAGS_OTHER})

# ----------------------------------------------------------------------------
# Optional helper targets:  cmake --build build --target assets
# ----------------------------------------------------------------------------
# Re-runs glslangValidator and refreshes the SPIR-V modules in shaders/.
add_custom_target(shaders
    DEPENDS "${PROJECT1_ROOT}/shaders/sprite.vert.spv"
            "${PROJECT1_ROOT}/shaders/sprite.frag.spv")
add_custom_target(assets DEPENDS shaders)
