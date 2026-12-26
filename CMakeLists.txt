cmake_minimum_required(VERSION 3.21)
project(OpenVLSI VERSION 2.0 LANGUAGES CXX)

# OpenVLSI: a macOS-first design suite (docs/rebuild.md). TreeSPICE (acutesim_engine/) is the simulator; the flow
# tools (Yosys, OpenROAD, KLayout, ...) are backends run as they are.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
if(WIN32)  # as the engine's CMakeLists: windows.h's min/max macros; M_PI needs _USE_MATH_DEFINES
    add_compile_definitions(NOMINMAX _USE_MATH_DEFINES)
endif()
if(MSVC)
    add_compile_options(/fp:strict)
else()
    add_compile_options(-fno-fast-math -frounding-math -ffp-contract=off)  # floating-point determinism
endif()

# GPU fronts in the engine (Dawn / WebGPU, Metal on macOS). Off by default: the app's foundation does not need it and
# Dawn dominates a clean build. ON provides dawn_native, which the engine picks up when built as a subdirectory.
option(OPENVLSI_GPU "Fetch and build Dawn for TreeSPICE's GPU fronts" OFF)
if(OPENVLSI_GPU)
    include(FetchContent)
    FetchContent_Declare(dawn GIT_REPOSITORY https://dawn.googlesource.com/dawn GIT_TAG chromium/6943
                         GIT_SHALLOW ON GIT_SUBMODULES "")
    foreach(opt DAWN_WERROR TINT_WERROR DAWN_BUILD_SAMPLES DAWN_USE_GLFW DAWN_USE_X11 DAWN_ENABLE_VULKAN
                DAWN_ENABLE_D3D12 DAWN_ENABLE_D3D11 DAWN_ENABLE_OPENGLES DAWN_ENABLE_DESKTOP_GL TINT_BUILD_TESTS
                DAWN_BUILD_TESTS)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    set(DAWN_ENABLE_METAL ${APPLE} CACHE BOOL "" FORCE)
    set(DAWN_FETCH_DEPENDENCIES ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(dawn)
endif()

add_subdirectory(acutesim_engine)

# Homebrew's full qt first: a machine with both qt and a newer qtbase otherwise mixes the two's plugins
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Widgets Network ShaderTools HINTS /opt/homebrew/opt/qt /usr/local/opt/qt)
find_package(SQLite3 REQUIRED)
# ponytail: Qt 6.9.0's FindWrapOpenGL links AGL, which the macOS 26 SDK no longer has; drop it (delete this once Homebrew's
# Qt no longer links it)
if(TARGET WrapOpenGL::WrapOpenGL)
    get_target_property(_gl WrapOpenGL::WrapOpenGL INTERFACE_LINK_LIBRARIES)
    list(FILTER _gl EXCLUDE REGEX "AGL")
    set_target_properties(WrapOpenGL::WrapOpenGL PROPERTIES INTERFACE_LINK_LIBRARIES "${_gl}")
endif()

# ── Design database: libraries (one SQLite file each), cells, views (docs/rebuild.md, oadb) ──────────────────────
# ── Process kits: what is known of each process, as files (docs/kits.md); those built in are resources ───────────
add_library(openvlsi_kit STATIC kit/kit.cpp)
target_include_directories(openvlsi_kit PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(openvlsi_kit PUBLIC Qt6::Core)
file(GLOB_RECURSE OPENVLSI_KITS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/kits/*)
qt_add_resources(openvlsi_kit "kits" PREFIX "/kits" BASE "${CMAKE_CURRENT_SOURCE_DIR}/kits" FILES ${OPENVLSI_KITS})
add_library(openvlsi_layout STATIC layout/gds.cpp layout/flatten.cpp layout/tech.cpp layout/drc.cpp layout/pcell.cpp layout/connectivity.cpp layout/field.cpp layout/route.cpp)
add_library(oadb STATIC oadb/oadb.cpp)
target_include_directories(oadb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oadb PUBLIC SQLite::SQLite3)

# ── Command layer: every action a typed, validated, undoable command ─────────────────────────────────────────────
# ── Schematic semantics: placement, connectivity, symbol generation ────────────────────────────────────────────
add_library(openvlsi_sch STATIC sch/schematic.cpp)
target_link_libraries(openvlsi_sch PUBLIC oadb)

# ── Worker processes (a process group with a watchdog), and simulation: netlister, TreeSPICE runs, raw files ─────
add_library(openvlsi_proc STATIC flow/subprocess.cpp)
target_include_directories(openvlsi_proc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
add_library(openvlsi_sim STATIC sim/netlist.cpp sim/run.cpp sim/calc.cpp sim/ade.cpp sim/verifier.cpp sim/chip_deck.cpp sim/high_sigma.cpp sim/veriloga.cpp flow/vcd.cpp)
target_link_libraries(openvlsi_sim PUBLIC openvlsi_sch openvlsi_proc Qt6::Core)

add_library(openvlsi_cmd STATIC cmd/registry.cpp cmd/core_commands.cpp cmd/schematic_commands.cpp cmd/sim_commands.cpp
            cmd/ade_commands.cpp cmd/pdk_commands.cpp cmd/kit_commands.cpp cmd/devices.cpp cmd/layout_commands.cpp cmd/layout_edit_commands.cpp cmd/verifier_commands.cpp cmd/flow_commands.cpp cmd/test_commands.cpp cmd/verify_commands.cpp cmd/signoff_commands.cpp cmd/rtl_commands.cpp cmd/char_commands.cpp cmd/job_commands.cpp cmd/formal_commands.cpp cmd/dft_commands.cpp dft/atpg.cpp)
target_include_directories(openvlsi_cmd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(openvlsi_layout PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(openvlsi_layout PUBLIC oadb openvlsi_kit Qt6::Core)
target_link_libraries(openvlsi_cmd PUBLIC oadb openvlsi_sch openvlsi_sim openvlsi_layout openvlsi_flow Qt6::Core)

# ── MCP server: the command registry over stdio JSON-RPC ─────────────────────────────────────────────────────────
add_library(openvlsi_mcp STATIC mcp/server.cpp)
target_link_libraries(openvlsi_mcp PUBLIC openvlsi_cmd)
add_executable(openvlsi-mcp mcp/main.cpp)
target_link_libraries(openvlsi-mcp PRIVATE openvlsi_mcp Qt6::Network)
# each executable that simulates finds treespice beside it, copied on every build: as the executable's POST_BUILD the
# copy ran only when it relinked, and an engine-only change left a stale treespice there
function(treespice_beside target)
    add_custom_target(${target}_treespice COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:treespice> $<TARGET_FILE_DIR:${target}>)
    add_dependencies(${target}_treespice treespice)
    add_dependencies(${target} ${target}_treespice)
endfunction()
treespice_beside(openvlsi-mcp)

# ── The app: the CIW and the tools' windows, every action a command through app::Session ───────────────────────────
set(CMAKE_AUTOMOC ON)
add_library(openvlsi_app STATIC app/session.cpp app/ciw.cpp app/library_manager.cpp app/scene.cpp app/canvas.cpp
            app/view_editor.cpp app/ade_explorer.cpp app/plot.cpp app/waveform_viewer.cpp app/theme.cpp app/icons.cpp
            app/palette.cpp app/navigator.cpp app/shell.cpp app/layout_viewer.cpp app/verifier.cpp app/explore.cpp app/formal_view.cpp app/patterns_view.cpp app/coverage_view.cpp app/floorplan_view.cpp app/implement.cpp app/test_stage.cpp app/verify_stage.cpp app/ui_commands.cpp app/ui_input.cpp app/api_server.cpp app/signoff.cpp app/rtl_stage.cpp app/netlist_view.cpp app/console.cpp app/jobs_panel.cpp)
# Tcl for the Tcl console, embedded (Tcl 9 carries its own script library zipped into libtcl)
# (Homebrew's first: the macOS SDK's Tcl.framework is 8.5)
find_path(TCL_INCLUDE_DIR tcl.h PATHS /opt/homebrew/opt/tcl-tk/include/tcl-tk /usr/local/opt/tcl-tk/include/tcl-tk NO_DEFAULT_PATH)
find_path(TCL_INCLUDE_DIR tcl.h PATH_SUFFIXES tcl9.1 tcl9.0 REQUIRED)
find_library(TCL_LIBRARY NAMES tcl9.1 tcl9.0 tcl91 tcl90 HINTS /opt/homebrew/opt/tcl-tk/lib /usr/local/opt/tcl-tk/lib REQUIRED)
target_link_libraries(openvlsi_app PUBLIC openvlsi_cmd openvlsi_mcp Qt6::Widgets Qt6::Network PRIVATE Qt6::GuiPrivate)  # QRhi: <rhi/qrhi.h>
target_include_directories(openvlsi_app PRIVATE ${TCL_INCLUDE_DIR})
target_link_libraries(openvlsi_app PRIVATE ${TCL_LIBRARY})
qt_add_shaders(openvlsi_app "canvas_shaders" PREFIX "/" BASE app FILES app/shaders/canvas.vert app/shaders/canvas.frag app/shaders/layout.vert app/shaders/layout.frag)
add_executable(OpenVLSI MACOSX_BUNDLE app/main.cpp)
target_link_libraries(OpenVLSI PRIVATE openvlsi_app)
# The user guide, for Help > User Guide (ui_help)
qt_add_resources(OpenVLSI "docs" PREFIX "/docs" BASE "${CMAKE_CURRENT_SOURCE_DIR}/docs" FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/guide.md")
# The Python client, for the Python console (it places a copy where python3 finds it)
qt_add_resources(OpenVLSI "python" PREFIX "/python" BASE "${CMAKE_CURRENT_SOURCE_DIR}/tools" FILES "${CMAKE_CURRENT_SOURCE_DIR}/tools/openvlsi.py")
treespice_beside(OpenVLSI)
set_target_properties(OpenVLSI PROPERTIES MACOSX_BUNDLE_GUI_IDENTIFIER org.openvlsi.OpenVLSI
                      MACOSX_BUNDLE_BUNDLE_NAME OpenVLSI MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})

# The deployable app (cmake --build build --target bundle): a copy in build/deploy with its Qt frameworks and plugins
# inside, so it needs nothing from Homebrew (tools/deploy_macos.sh)
find_program(MACDEPLOYQT macdeployqt HINTS /opt/homebrew/opt/qt/bin /usr/local/opt/qt/bin)
if(APPLE AND MACDEPLOYQT)
    add_custom_target(bundle
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${CMAKE_BINARY_DIR}/deploy
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/deploy
        COMMAND cp -R $<TARGET_BUNDLE_DIR:OpenVLSI> ${CMAKE_BINARY_DIR}/deploy/
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/deploy_macos.sh ${MACDEPLOYQT} ${CMAKE_BINARY_DIR}/deploy/OpenVLSI.app
        DEPENDS OpenVLSI VERBATIM)
endif()

# ── Flow backends (Yosys / OpenROAD / KLayout drivers, report parsers) and the RV32I SoC ─────────────────────────
add_library(openvlsi_flow STATIC flow/yosys_log_parser.cpp flow/openroad_report_parser.cpp
            flow/klayout_report_parser.cpp flow/def_parser.cpp flow/rtl_flow.cpp flow/crosstalk.cpp flow/dynamic.cpp flow/coverage.cpp)
target_include_directories(openvlsi_flow PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(openvlsi_flow PUBLIC openvlsi_proc openvlsi_kit)  # the tools run as processes: nothing of the engine
add_library(openvlsi_soc STATIC soc/rv32i.cpp soc/soc.cpp)
target_include_directories(openvlsi_soc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(openvlsi_soc PUBLIC acutesim_engine)

# ── Tests ─────────────────────────────────────────────────────────────────────────────────────────────────────────
enable_testing()
foreach(t test_oadb test_commands test_mcp test_schematic test_simulation test_ade test_library_manager test_view_editor test_ade_explorer test_waveforms test_shell test_layout test_layout_edit test_verifier test_implement test_chip_test test_api)
    add_executable(${t} tests/${t}.cpp)
    add_test(NAME ${t} COMMAND ${t})
endforeach()
target_link_libraries(test_oadb PRIVATE oadb)
target_link_libraries(test_commands PRIVATE openvlsi_cmd)
target_link_libraries(test_schematic PRIVATE openvlsi_cmd)
foreach(t test_simulation test_ade)
    target_link_libraries(${t} PRIVATE openvlsi_cmd)
    target_compile_definitions(${t} PRIVATE OPENVLSI_TREESPICE="$<TARGET_FILE:treespice>")
    add_dependencies(${t} treespice)
endforeach()
target_link_libraries(test_mcp PRIVATE openvlsi_mcp)
target_link_libraries(test_library_manager PRIVATE openvlsi_app)
target_link_libraries(test_view_editor PRIVATE openvlsi_app)
target_link_libraries(test_ade_explorer PRIVATE openvlsi_app)
target_link_libraries(test_waveforms PRIVATE openvlsi_app)
target_link_libraries(test_shell PRIVATE openvlsi_app)
target_link_libraries(test_layout PRIVATE openvlsi_app)
target_link_libraries(test_layout_edit PRIVATE openvlsi_app)
target_link_libraries(test_verifier PRIVATE openvlsi_app)
target_link_libraries(test_implement PRIVATE openvlsi_app)
target_link_libraries(test_chip_test PRIVATE openvlsi_app)
target_link_libraries(test_api PRIVATE openvlsi_app)
target_compile_definitions(test_api PRIVATE OPENVLSI_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}")
treespice_beside(test_waveforms)
treespice_beside(test_ade_explorer)
# the plugins of the Qt this links (a machine with a second, stale Qt prefix otherwise finds no platform plugin)
set_tests_properties(test_library_manager test_view_editor test_ade_explorer test_waveforms test_shell test_layout test_layout_edit test_verifier test_implement test_chip_test test_api PROPERTIES ENVIRONMENT
                     "QT_QPA_PLATFORM=offscreen;QT_PLUGIN_PATH=$<TARGET_FILE_DIR:Qt6::QOffscreenIntegrationPlugin>/..")
target_compile_definitions(test_mcp PRIVATE OPENVLSI_MCP_EXE="$<TARGET_FILE:openvlsi-mcp>")

# The flow and SoC gates skip (and pass) without their tools: ~/eda (scripts/setup_eda_tools.sh), datasets/
foreach(t test_eda_drivers test_rtl_flow test_firmware_on_silicon test_soc_hello test_flow_commands test_formal test_dft test_crosstalk test_dynamic test_high_sigma)
    add_executable(${t} tests/${t}.cpp)
    add_test(NAME ${t} COMMAND ${t})
    target_link_libraries(${t} PRIVATE openvlsi_flow openvlsi_soc)
    target_compile_definitions(${t} PRIVATE SOC_DATASETS="${CMAKE_CURRENT_SOURCE_DIR}/datasets")
endforeach()
target_link_libraries(test_flow_commands PRIVATE openvlsi_cmd)
target_link_libraries(test_formal PRIVATE openvlsi_cmd)
target_link_libraries(test_dft PRIVATE openvlsi_cmd)
target_link_libraries(test_high_sigma PRIVATE openvlsi_sim)

if(APPLE)
    # Real mouse and keyboard from outside the app, for tools/ui_test.py --backend os (macOS asks for Accessibility permission)
    add_executable(os_input tools/os_input.cpp)
    target_link_libraries(os_input PRIVATE "-framework ApplicationServices" "-framework CoreFoundation")
endif()
add_test(NAME ui_input COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/ui_test.py --app $<TARGET_FILE:OpenVLSI> --mcp $<TARGET_FILE:openvlsi-mcp> --backend qt)
set_tests_properties(ui_input PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_PLUGIN_PATH=/opt/homebrew/opt/qt/share/qt/plugins")
add_test(NAME api_check COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/api_check.py --app $<TARGET_FILE:OpenVLSI> --mcp $<TARGET_FILE:openvlsi-mcp>)
set_tests_properties(api_check PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_PLUGIN_PATH=/opt/homebrew/opt/qt/share/qt/plugins")
add_test(NAME kit_gate COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/kit_gate.py --mcp $<TARGET_FILE:openvlsi-mcp>)
set_tests_properties(kit_gate PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME engine_isolation COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_engine_isolation.py
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
