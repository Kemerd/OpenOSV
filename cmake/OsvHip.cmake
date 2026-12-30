# =============================================================================
#  OsvHip.cmake
#
#  Locates the AMD ROCm / HIP SDK (e.g. C:\Program Files\AMD\ROCm\6.4 on
#  Windows, or /opt/rocm on Linux), exposes the host runtime target
#  `osv_hip_host`, and provides `osv_compile_hip_kernels()` to compile `.hip`
#  kernel translation units with AMD's Clang HIP compiler (`clang++ -x hip`)
#  while the rest of OpenOSV compiles with the project's C++20 host compiler
#  (MSVC cl.exe on Windows, GCC/Clang on Linux).
#
#  Numerical policy (matching OsvCuda.cmake and CPU reference):
#    -ffp-contract=off     no fused multiply-add contraction (matches /fp:precise)
#    -fno-fast-math        keep IEEE division/sqrt and precise transcendentals
# =============================================================================
if(TARGET osv_hip_host)
  return()
endif()

set(OSV_HIP_ARCHITECTURES "gfx1032"
    CACHE STRING "AMD GPU offload architectures for HIP (semicolon-separated, e.g. gfx1032;gfx1100)")
set(OSV_HIP_ROOT ""
    CACHE PATH "AMD ROCm / HIP SDK installation root (e.g. C:/Program Files/AMD/ROCm/6.4)")

# Locate the ROCm / HIP SDK root if not explicitly specified.
set(_osv_hip_candidates)
if(OSV_HIP_ROOT)
  list(APPEND _osv_hip_candidates "${OSV_HIP_ROOT}")
endif()
if(DEFINED ENV{HIP_PATH} AND NOT "$ENV{HIP_PATH}" STREQUAL "")
  file(TO_CMAKE_PATH "$ENV{HIP_PATH}" _env_hip_path)
  list(APPEND _osv_hip_candidates "${_env_hip_path}")
endif()
if(DEFINED ENV{ROCM_PATH} AND NOT "$ENV{ROCM_PATH}" STREQUAL "")
  file(TO_CMAKE_PATH "$ENV{ROCM_PATH}" _env_rocm_path)
  list(APPEND _osv_hip_candidates "${_env_rocm_path}")
endif()
if(WIN32)
  list(APPEND _osv_hip_candidates
    "C:/Program Files/AMD/ROCm/6.4"
    "C:/Program Files/AMD/ROCm/6.3"
    "C:/Program Files/AMD/ROCm/6.2"
    "C:/Program Files/AMD/ROCm/6.1"
    "C:/Program Files/AMD/ROCm/5.7"
  )
else()
  list(APPEND _osv_hip_candidates "/opt/rocm")
endif()

set(_osv_hip_found_root "")
foreach(_cand IN LISTS _osv_hip_candidates)
  if(EXISTS "${_cand}/include/hip/hip_runtime_api.h")
    set(_osv_hip_found_root "${_cand}")
    break()
  endif()
endforeach()

if(NOT _osv_hip_found_root)
  message(FATAL_ERROR
    "OSV_ENABLE_HIP is ON, but AMD HIP SDK headers (include/hip/hip_runtime_api.h) were not found.\n"
    "Set OSV_HIP_ROOT (or HIP_PATH / ROCM_PATH) to your ROCm installation, e.g.:\n"
    "  -DOSV_HIP_ROOT=\"C:/Program Files/AMD/ROCm/6.4\"")
endif()

# Normalize and persist the resolved path.
get_filename_component(OSV_HIP_RESOLVED_ROOT "${_osv_hip_found_root}" ABSOLUTE)
set(OSV_HIP_INCLUDE_DIR "${OSV_HIP_RESOLVED_ROOT}/include")

# Locate Clang with AMDGPU HIP support inside the ROCm / HIP SDK.
find_program(OSV_HIP_CLANG
  NAMES clang++ amdclang++
  HINTS
    "${OSV_HIP_RESOLVED_ROOT}/bin"
    "${OSV_HIP_RESOLVED_ROOT}/llvm/bin"
  NO_DEFAULT_PATH
)
if(NOT OSV_HIP_CLANG)
  find_program(OSV_HIP_CLANG NAMES amdclang++ clang++ hipcc)
endif()
if(NOT OSV_HIP_CLANG)
  message(FATAL_ERROR
    "OSV_ENABLE_HIP is ON, but clang++ / amdclang++ was not found under '${OSV_HIP_RESOLVED_ROOT}'.\n"
    "Expected '${OSV_HIP_RESOLVED_ROOT}/bin/clang++.exe' (Windows) or '${OSV_HIP_RESOLVED_ROOT}/llvm/bin/clang++' (Linux).")
endif()

# Locate the HIP host runtime import/shared library (amdhip64).
find_library(OSV_HIP_RUNTIME_LIB
  NAMES amdhip64 amdhip64_6
  HINTS
    "${OSV_HIP_RESOLVED_ROOT}/lib"
    "${OSV_HIP_RESOLVED_ROOT}/lib64"
  NO_DEFAULT_PATH
)
if(NOT OSV_HIP_RUNTIME_LIB)
  message(FATAL_ERROR
    "OSV_ENABLE_HIP is ON, but amdhip64 library was not found under '${OSV_HIP_RESOLVED_ROOT}/lib'.")
endif()

add_library(osv_hip_host INTERFACE)
target_include_directories(osv_hip_host SYSTEM INTERFACE "${OSV_HIP_INCLUDE_DIR}")
target_compile_definitions(osv_hip_host INTERFACE __HIP_PLATFORM_AMD__=1)
target_link_libraries(osv_hip_host INTERFACE "${OSV_HIP_RUNTIME_LIB}")

# Locate the runtime DLL on Windows so callers can optionally stage/check it.
set(OSV_HIP_RUNTIME_DLL "" CACHE INTERNAL "Path to amdhip64 DLL in ROCm SDK (informational)")
if(WIN32)
  file(GLOB _osv_hip_dlls "${OSV_HIP_RESOLVED_ROOT}/bin/amdhip64*.dll")
  if(_osv_hip_dlls)
    list(GET _osv_hip_dlls 0 _first_hip_dll)
    set(OSV_HIP_RUNTIME_DLL "${_first_hip_dll}" CACHE INTERNAL "" FORCE)
  endif()
endif()

# -----------------------------------------------------------------------------
#  osv_compile_hip_kernels(OUT_OBJECTS
#    SOURCES <file1.hip> [<file2.hip> ...]
#    INCLUDE_DIRS <dir1> [<dir2> ...]
#    DEPENDS <header1> [<header2> ...])
#
#  Compiles each `.hip` translation unit via `clang++ -x hip` into a native
#  object file (`.obj` on Windows MSVC ABI, `.o` on Linux) containing both the
#  `extern "C"` host launchers and the embedded AMDGPU HSACO device code for
#  every architecture listed in OSV_HIP_ARCHITECTURES.
# -----------------------------------------------------------------------------
function(osv_compile_hip_kernels out_var)
  cmake_parse_arguments(ARG "" "" "SOURCES;INCLUDE_DIRS;DEPENDS" ${ARGN})
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "osv_compile_hip_kernels: SOURCES is required")
  endif()

  set(_arch_flags)
  foreach(_arch IN LISTS OSV_HIP_ARCHITECTURES)
    string(STRIP "${_arch}" _arch)
    if(_arch)
      list(APPEND _arch_flags "--offload-arch=${_arch}")
    endif()
  endforeach()
  if(NOT _arch_flags)
    message(FATAL_ERROR "OSV_HIP_ARCHITECTURES must specify at least one AMD GPU arch (e.g. gfx1032)")
  endif()

  set(_inc_flags "-I${OSV_HIP_INCLUDE_DIR}")
  foreach(_dir IN LISTS ARG_INCLUDE_DIRS)
    list(APPEND _inc_flags "-I${_dir}")
  endforeach()

  set(_platform_flags)
  if(WIN32)
    # Match MSVC's /MD (Release) or /MDd (Debug) CRT so the clang-compiled .obj
    # links cleanly into MSVC targets with zero CRT mismatch warnings.
    list(APPEND _platform_flags
      "-fms-runtime-lib=$<IF:$<CONFIG:Debug>,dll_dbg,dll>"
      "-D_CRT_SECURE_NO_WARNINGS"
      "-Wno-ignored-attributes"
      "-Wno-deprecated-declarations"
    )
    set(_obj_ext ".obj")
  else()
    list(APPEND _platform_flags "-fPIC")
    set(_obj_ext ".o")
  endif()

  set(_opt_flags "$<IF:$<CONFIG:Debug>,-O0,-O2>")

  set(_obj_dir "${CMAKE_CURRENT_BINARY_DIR}/hip_objects")
  file(MAKE_DIRECTORY "${_obj_dir}")

  set(_compiled_objs)
  foreach(_src IN LISTS ARG_SOURCES)
    get_filename_component(_abs_src "${_src}" ABSOLUTE)
    get_filename_component(_stem "${_abs_src}" NAME_WE)
    set(_obj "${_obj_dir}/${_stem}${_obj_ext}")
    add_custom_command(
      OUTPUT "${_obj}"
      COMMAND "${OSV_HIP_CLANG}"
        -x hip
        "--rocm-path=${OSV_HIP_RESOLVED_ROOT}"
        ${_arch_flags}
        -D__HIP_PLATFORM_AMD__=1
        -std=c++20
        ${_opt_flags}
        -ffp-contract=off
        -fno-fast-math
        ${_platform_flags}
        ${_inc_flags}
        -c "${_abs_src}"
        -o "${_obj}"
      DEPENDS "${_abs_src}" ${ARG_DEPENDS}
      COMMENT "Compiling HIP kernel ${_stem}.hip (${OSV_HIP_ARCHITECTURES})"
      VERBATIM
    )
    set_source_files_properties("${_obj}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    list(APPEND _compiled_objs "${_obj}")
  endforeach()

  set(${out_var} "${_compiled_objs}" PARENT_SCOPE)
endfunction()

message(STATUS "AMD HIP SDK: ${OSV_HIP_RESOLVED_ROOT} (compiler: ${OSV_HIP_CLANG}, lib: ${OSV_HIP_RUNTIME_LIB}, archs: ${OSV_HIP_ARCHITECTURES})")
