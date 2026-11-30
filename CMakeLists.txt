cmake_minimum_required(VERSION 3.25)
project(TAShonored VERSION 0.1.0 LANGUAGES C CXX)

# Dishonored.exe is a 32-bit program. A DLL can only be loaded into a process
# of the same bitness, so everything here must be built as x86 (Win32).
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "TAShonored must be built as 32-bit. Use the 'x86' preset (cmake --preset x86).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Link the C runtime statically so users don't need any VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Put the DLL and the loader next to each other (build/x86/bin/<Config>/).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# --- Third-party libraries (downloaded at configure time, pinned to exact tags) ---
# SOURCE_SUBDIR points at a folder that doesn't exist, so CMake only downloads the
# sources and we define the targets ourselves below.
include(FetchContent)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.92.9b
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  _no_cmake)
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.4
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  _no_cmake)
FetchContent_MakeAvailable(imgui minhook)

# Dear ImGui: immediate-mode UI library + the DirectX 9 and Win32 backends.
add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx9.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)

# MinHook: redirects ("hooks") functions inside the game process to our code.
add_library(minhook STATIC
    ${minhook_SOURCE_DIR}/src/buffer.c
    ${minhook_SOURCE_DIR}/src/hook.c
    ${minhook_SOURCE_DIR}/src/trampoline.c
    ${minhook_SOURCE_DIR}/src/hde/hde32.c
    ${minhook_SOURCE_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)

# --- TAShonored.dll: the part that runs inside Dishonored.exe ---
add_library(TAShonored SHARED
    src/dll/dllmain.cpp
    src/dll/log.cpp
    src/dll/paths.cpp
    src/dll/game.cpp
    src/dll/render_hook.cpp
    src/dll/overlay.cpp
    src/dll/panel_practice.cpp
    src/dll/panel_settings.cpp
    src/dll/panel_tas.cpp
    src/dll/panel_editor.cpp
    src/dll/pickups.cpp
    src/dll/triggers.cpp
    src/dll/kismet.cpp
    src/dll/time_control.cpp
    src/dll/hotkeys.cpp
    src/dll/settings.cpp
    src/dll/world_draw.cpp
    src/dll/trail.cpp
    src/dll/practice.cpp
    src/dll/noblind.cpp
    src/dll/savefiles.cpp
    src/dll/determinism.cpp
    src/dll/input_hook.cpp
    src/dll/replay.cpp
    src/dll/replay_file.cpp
    src/dll/replay_player.cpp
    src/dll/replay_recorder.cpp
    src/dll/keynames.cpp
    src/dll/tasinputs_edit.cpp)
target_link_libraries(TAShonored PRIVATE imgui minhook d3d9)
target_compile_definitions(TAShonored PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX
    TASHONORED_VERSION="${PROJECT_VERSION}")
target_compile_options(TAShonored PRIVATE /W4 /permissive-)

# --- TAShonoredLoader.exe: injects the DLL into a running Dishonored.exe ---
add_executable(TAShonoredLoader src/loader/main.cpp)
target_compile_definitions(TAShonoredLoader PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(TAShonoredLoader PRIVATE /W4 /permissive-)

# --- TasInputsCheck.exe: a developer tool that tests the input editor's file model on real
# recordings, outside the game (round trips, key reads, edit and undo). Not shipped.
add_executable(TasInputsCheck
    tools/tasinputs_check/main.cpp
    src/dll/tasinputs_edit.cpp
    src/dll/keynames.cpp)
target_include_directories(TasInputsCheck PRIVATE src/dll)
target_compile_definitions(TasInputsCheck PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(TasInputsCheck PRIVATE /W4 /permissive-)
