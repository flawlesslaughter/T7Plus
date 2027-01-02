cmake_minimum_required(VERSION 3.20)
project(Tekken7Plus LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# MinHook (function hooks) and miniz (zip files for the updater). Both are downloaded by CMake the first time.
include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG 6c159f4e551edaff1bc00b4dd267fa53bfabca74
)
FetchContent_Declare(
    miniz
    GIT_REPOSITORY https://github.com/richgel999/miniz.git
    GIT_TAG 3.0.2
)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_HEADER_ONLY OFF CACHE BOOL "" FORCE)
set(AMALGAMATE_SOURCES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(minhook miniz)

set(COMMON_DEFS WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# t7plus.dll: the mod itself
add_library(t7plus SHARED
    src/dllmain.cpp            # start: loads the settings, starts every feature
    src/t7plus_common.cpp      # settings, log, input delay, rollback, stage helpers
    src/savestate.cpp          # practice save states
    src/steam_p2p.cpp          # talks to the other player's T7Plus
    src/online_rematch.cpp     # instant rematch and the rematch menus
    src/boot_and_menu.cpp      # startup, main menu, loading screens
    src/punish_core.cpp        # Practice Punish: recordings and slots
    src/punish_game.cpp        # Practice Punish: drives the dummy
    src/punish_menu.cpp        # our rows and pages in the practice menu
    src/wall_reset.cpp         # practice restarts, toggles, bottom button bar
    src/practice_binds.cpp     # Practice Mode Binds
    src/save_prompt.cpp        # Yes / No box
    src/customize_unlock.cpp   # Unlock Customization
    src/lobby_controls.cpp     # Controller Setup in an online lobby
    src/frame_timing.cpp       # frame timing log for developers (off by default)
    src/rollback_log.cpp       # rollback counter for the log
    src/punish_overlay.cpp     # on-screen text in its own window
)
target_include_directories(t7plus PRIVATE src)
target_link_libraries(t7plus PRIVATE minhook gdiplus)
target_compile_definitions(t7plus PRIVATE ${COMMON_DEFS})

# T7PlusLauncher.exe: starts the game with t7plus.dll.
# Built like this it never looks for updates, so your own build isn't replaced by a release.
add_executable(T7PlusLauncher WIN32 src/launcher.cpp src/launcher.rc)
target_include_directories(T7PlusLauncher PRIVATE src)
target_compile_definitions(T7PlusLauncher PRIVATE ${COMMON_DEFS})

# The launcher in the official downloads: the same, but it asks about new versions.
add_executable(T7PlusLauncherOfficial WIN32 EXCLUDE_FROM_ALL src/launcher.cpp src/launcher.rc)
target_include_directories(T7PlusLauncherOfficial PRIVATE src)
target_compile_definitions(T7PlusLauncherOfficial PRIVATE ${COMMON_DEFS} T7PLUS_OFFICIAL_BUILD)
set_target_properties(T7PlusLauncherOfficial PROPERTIES
    OUTPUT_NAME T7PlusLauncher
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/Release/official)

# T7PlusUpdater.exe
add_executable(T7PlusUpdater WIN32 src/updater.cpp src/updater_ui.cpp src/updater.rc)
target_include_directories(T7PlusUpdater PRIVATE src)
target_link_libraries(T7PlusUpdater PRIVATE winhttp bcrypt miniz d2d1 dwrite dwmapi)
target_compile_definitions(T7PlusUpdater PRIVATE ${COMMON_DEFS})

# Test of the punish code, runs without the game
add_executable(punish_core_test EXCLUDE_FROM_ALL tests/punish_core_test.cpp src/punish_core.cpp)
target_include_directories(punish_core_test PRIVATE src)
