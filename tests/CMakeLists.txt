# =============================================================================
#  OpenOSV test-suite (Catch2 v3)
#
#  Tags:
#    [sample]     needs the sample .OSV clip (SKIPs when absent)
#    [cuda]       needs a CUDA device
#    [opencl]     needs an OpenCL device
#    [hwaccel]    needs a hardware video decoder
#    [ffmpeg-exe] needs ffmpeg.exe on PATH (or OSV_FFMPEG_EXE)
#  Catch2's SKIP() exits with code 4, which is registered below so ctest shows
#  skipped tests as "Not Run" rather than failures.
# =============================================================================
find_package(Catch2 3 CONFIG REQUIRED)
include(Catch)

file(GLOB OSV_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/unit/*.cpp")

add_executable(osv_tests TestMain.cpp ${OSV_TEST_SOURCES})
target_include_directories(osv_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Link every module that exists; tests for modules not yet written simply do
# not exist in the glob above.
set(_osv_test_libs osv_core)
foreach(_m container meta color video geom render io)
  if(TARGET osv_${_m})
    list(APPEND _osv_test_libs osv_${_m})
  endif()
endforeach()
target_link_libraries(osv_tests PRIVATE ${_osv_test_libs} Catch2::Catch2 nlohmann_json::nlohmann_json)

target_compile_definitions(osv_tests PRIVATE
  OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}"
  OSV_SAMPLE_LRF_FILE="${OSV_SAMPLE_LRF_FILE}"
  OSV_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
  OSV_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
  # The committed .cube LUTs (build output of scripts/gen_luts.ps1); the cube
  # test regenerates one and compares it against the committed copy.
  OSV_LUTS_DIR="${CMAKE_SOURCE_DIR}/luts"
  OSV_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test-output"
)
if(TARGET osvtool)
  target_compile_definitions(osv_tests PRIVATE OSV_TOOL_PATH="$<TARGET_FILE:osvtool>")
  add_dependencies(osv_tests osvtool)
endif()

# [gui] OpenOSV Studio's UI-free half (tools/osvgui): the queue scan, the
# settings file, the command builder and the progress parser.
if(TARGET osvgui_core)
  target_link_libraries(osv_tests PRIVATE osvgui_core)
  target_compile_definitions(osv_tests PRIVATE OSV_HAVE_GUI_CORE=1)
endif()

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test-output")

# The GPU decoder tests drive the CUDA driver API directly (contexts,
# pointer attributes, device-to-host downloads of the cached frames).
if(OSV_ENABLE_CUDA AND TARGET CUDA::cuda_driver)
  target_link_libraries(osv_tests PRIVATE CUDA::cuda_driver)
  if(WIN32)
    # nvcuda.dll comes with the NVIDIA display driver, not the toolkit.  A
    # machine (or CI runner) without one must still START the suite - ctest
    # lists the tests by running it - and the GPU tests then SKIP: they ask
    # the CUDA runtime for a device before any driver call, as osvtool does.
    target_link_options(osv_tests PRIVATE "/DELAYLOAD:nvcuda.dll")
    target_link_libraries(osv_tests PRIVATE delayimp)
  endif()
endif()
if(WIN32 AND TARGET osv_render_hip)
  # The same for amdhip64_6.dll in a build with the HIP backend: without AMD's
  # runtime the suite could not start.  HipDelayLoad.cpp stands in for the
  # missing DLL, which the HIP objects call from static constructors.
  target_sources(osv_tests PRIVATE "${CMAKE_SOURCE_DIR}/tools/osvtool/HipDelayLoad.cpp")
  target_link_options(osv_tests PRIVATE "/DELAYLOAD:amdhip64_6.dll")
  target_link_libraries(osv_tests PRIVATE delayimp)
endif()

# -----------------------------------------------------------------------------
#  osv_gpu_decode_bench: GpuClipDecoder timings (open, park cold / session /
#  hit, sequential with and without decode-ahead, VRAM).  Run by hand; it is
#  deliberately NOT registered with ctest because timings on a shared machine
#  are not pass/fail material.
# -----------------------------------------------------------------------------
if(OSV_ENABLE_CUDA AND TARGET CUDA::cuda_driver)
  add_executable(osv_gpu_decode_bench bench/GpuDecodeBench.cpp)
  target_link_libraries(osv_gpu_decode_bench PRIVATE osv_video osv_meta osv_container osv_core CUDA::cuda_driver)
  target_compile_definitions(osv_gpu_decode_bench PRIVATE OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}")
  set_target_properties(osv_gpu_decode_bench PROPERTIES FOLDER "osv/bench")
endif()

# -----------------------------------------------------------------------------
#  osv_decoder_open_bench: what opening (and re-opening) a video decoder costs,
#  phase by phase, per back-end and demux mode.  Run by hand; NOT registered
#  with ctest for the same reason as the GPU decode bench.
# -----------------------------------------------------------------------------
add_executable(osv_decoder_open_bench bench/DecoderOpenBench.cpp)
target_link_libraries(osv_decoder_open_bench PRIVATE osv_video osv_meta osv_container osv_core)
target_compile_definitions(osv_decoder_open_bench PRIVATE OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}")
set_target_properties(osv_decoder_open_bench PROPERTIES FOLDER "osv/bench")

catch_discover_tests(osv_tests
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  PROPERTIES SKIP_RETURN_CODE 4
  DISCOVERY_MODE PRE_TEST
)

# -----------------------------------------------------------------------------
#  osv_gpu_analysis_bench - what one parallax measurement costs on the CPU and
#  on the GPU (docs/DIRECT_GPU.md, WP-B; see bench/GpuAnalysisBench.cpp).
#
#  A measurement tool, NOT a test: its numbers depend on the machine and it
#  asserts nothing, so it is built with the suite (always against the modules
#  just built) but never registered with ctest.
# -----------------------------------------------------------------------------
if(TARGET osv_render_cuda)
  add_executable(osv_gpu_analysis_bench bench/GpuAnalysisBench.cpp)
  target_link_libraries(osv_gpu_analysis_bench PRIVATE ${_osv_test_libs})
  target_compile_definitions(osv_gpu_analysis_bench PRIVATE OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}")
  set_target_properties(osv_gpu_analysis_bench PROPERTIES FOLDER "tests")
  # FFmpeg and friends beside the executable, as osvtool does.
  add_custom_command(TARGET osv_gpu_analysis_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:osv_gpu_analysis_bench>
            $<TARGET_FILE_DIR:osv_gpu_analysis_bench>
    COMMAND_EXPAND_LISTS)
endif()

# -----------------------------------------------------------------------------
#  osv_seam_carve_bench - [WP-SEAM] the carved seam against the feather blend
#  on the sample clip: ghost / seam-edge metrics, TIFF crops, seam jitter over
#  time and the render / carve cost (see bench/SeamCarveBench.cpp).
#
#  A measurement tool, NOT a test: it asserts nothing and is never registered
#  with ctest.
# -----------------------------------------------------------------------------
add_executable(osv_seam_carve_bench bench/SeamCarveBench.cpp)
target_link_libraries(osv_seam_carve_bench PRIVATE ${_osv_test_libs})
target_compile_definitions(osv_seam_carve_bench PRIVATE OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}")
set_target_properties(osv_seam_carve_bench PROPERTIES FOLDER "tests")
# Runtime DLLs beside the executable: a Windows-only step (the list is empty
# on RPATH platforms, where copy_if_different would have nothing to copy).
if(WIN32)
  add_custom_command(TARGET osv_seam_carve_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:osv_seam_carve_bench>
            $<TARGET_FILE_DIR:osv_seam_carve_bench>
    COMMAND_EXPAND_LISTS)
endif()

# -----------------------------------------------------------------------------
#  osv_flare_bench - what the sun ghost / veil removal finds, removes, damages
#  and costs on a real clip (WP-FLARE, docs/research/FLARE.md).  A measurement
#  tool like the one above: built with the suite, never registered with ctest.
# -----------------------------------------------------------------------------
if(TARGET osv_render_cuda)
  add_executable(osv_flare_bench bench/FlareBench.cpp)
  target_link_libraries(osv_flare_bench PRIVATE ${_osv_test_libs})
  target_compile_definitions(osv_flare_bench PRIVATE OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}")
  set_target_properties(osv_flare_bench PROPERTIES FOLDER "tests")
  add_custom_command(TARGET osv_flare_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:osv_flare_bench>
            $<TARGET_FILE_DIR:osv_flare_bench>
    COMMAND_EXPAND_LISTS)
endif()

# -----------------------------------------------------------------------------
#  macOS: the SDK-free half of the Premiere plug-ins (tests/macos/CMakeLists.txt
#  explains why it is tested without the Adobe SDKs).  Needs the Metal
#  backend, which every macOS preset builds.
# -----------------------------------------------------------------------------
if(APPLE AND TARGET osv_metal)
  add_subdirectory(macos)
endif()

# -----------------------------------------------------------------------------
#  [WP-PANEL] The companion panel's JavaScript (panel/, docs/PANEL.md).
#
#  Plain Node with its built-in runner (node:test) and no npm packages: the
#  pure rules, the controller, both host adapters against mocks of Premiere's
#  UXP and ExtendScript DOMs, the view in a fake DOM, and the identity checks
#  against plugins/reframe.  Registered only when Node 18 or later is found,
#  so a machine or CI runner without Node still passes the suite.
# -----------------------------------------------------------------------------
find_program(OSV_NODE_EXECUTABLE NAMES node DOC "Node.js, for the companion panel tests")
if(OSV_NODE_EXECUTABLE)
  execute_process(COMMAND "${OSV_NODE_EXECUTABLE}" --version
                  OUTPUT_VARIABLE _osv_node_version
                  OUTPUT_STRIP_TRAILING_WHITESPACE
                  RESULT_VARIABLE _osv_node_result
                  ERROR_QUIET)
  set(_osv_node_major 0)
  if(_osv_node_result EQUAL 0 AND _osv_node_version MATCHES "^v([0-9]+)\\.")
    set(_osv_node_major "${CMAKE_MATCH_1}")
  endif()
  if(_osv_node_major GREATER_EQUAL 18)
    add_test(NAME panel.js
             COMMAND "${OSV_NODE_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/panel/tests/run.js"
             WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(panel.js PROPERTIES LABELS "panel" TIMEOUT 120)
    message(STATUS "  Panel tests    : Node ${_osv_node_version}")
  else()
    message(STATUS "  Panel tests    : skipped (need Node 18+, found '${_osv_node_version}')")
  endif()
else()
  message(STATUS "  Panel tests    : skipped (no Node.js on PATH)")
endif()

# -----------------------------------------------------------------------------
#  osv_cli_tests - [WP-V-CLI] the osvtool contract the VEGAS extension uses:
#  `probe --json -` (stdout carries only the JSON, stable top-level keys) and
#  `extract --audio out.wav` (the importer AudioDecoder's samples, bit for bit).
#
#  A separate executable because the comparison needs the plug-in engine's
#  AudioDecoder (plugins/importer/ImporterAudio.cpp), which osv_tests does not
#  link.  It also carries the importer's SceneLightStage for the same reason
#  (its request identity and answer cache, on files no decoder opens).
#  CPU-only: AAC decoding is plain FFmpeg, nothing here opens NVDEC, CUDA or
#  D3D11VA.
#
#  [WP-FLARE] It also holds the tests of the engine's SDK-free sun ghost stage
#  (plugins/importer/FlareStage.cpp, test_flare_stage.cpp), driven directly
#  with host-decoded frames of the sample clip: the scene-brightness gate is a
#  decision on a clip's metadata that no host-loaded test can feed it.
# -----------------------------------------------------------------------------
if(TARGET osvtool)
  set(_osv_cli_importer "${CMAKE_SOURCE_DIR}/plugins/importer")
  set(_osv_cli_common   "${CMAKE_SOURCE_DIR}/plugins/common")
  if(WIN32)
    set(_osv_cli_log "${_osv_cli_common}/PluginLog.cpp")
  else()
    set(_osv_cli_log "${_osv_cli_common}/PluginLogPosix.cpp")
  endif()
  add_executable(osv_cli_tests
    cli/TestMain.cpp
    cli/test_vegas_cli.cpp
    cli/test_scene_light_stage.cpp   # the importer's Scene Light stage: request identity, answer cache
    cli/test_flare_stage.cpp  # [WP-FLARE] the scene-brightness gate and the stage's answers
    "${_osv_cli_importer}/ImporterAudio.cpp"
    "${_osv_cli_importer}/AudioExport.cpp"
    "${_osv_cli_importer}/SceneLightStage.cpp"
    "${_osv_cli_importer}/FlareStage.cpp"
    "${_osv_cli_log}")
  target_include_directories(osv_cli_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${_osv_cli_importer}"
    "${_osv_cli_common}"
    "${CMAKE_CURRENT_SOURCE_DIR}/premiere/mockhost")   # TestLogIsolation.h
  target_link_libraries(osv_cli_tests PRIVATE ${_osv_test_libs} Catch2::Catch2 nlohmann_json::nlohmann_json)
  target_compile_definitions(osv_cli_tests PRIVATE
    OSV_SAMPLE_FILE="${OSV_SAMPLE_FILE}"
    OSV_SAMPLE_LRF_FILE="${OSV_SAMPLE_LRF_FILE}"
    OSV_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"       # TestSample.h names them all
    OSV_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    OSV_LUTS_DIR="${CMAKE_SOURCE_DIR}/luts"
    OSV_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/test-output"
    OSV_TOOL_PATH="$<TARGET_FILE:osvtool>")
  add_dependencies(osv_cli_tests osvtool)
  set_target_properties(osv_cli_tests PROPERTIES FOLDER "tests")
  if(WIN32)
    # FFmpeg and friends beside the executable, as osvtool does.
    add_custom_command(TARGET osv_cli_tests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:osv_cli_tests> $<TARGET_FILE_DIR:osv_cli_tests>
      COMMAND_EXPAND_LISTS)
  endif()
  catch_discover_tests(osv_cli_tests
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    PROPERTIES SKIP_RETURN_CODE 4
    DISCOVERY_MODE PRE_TEST
  )
endif()
