cmake_minimum_required(VERSION 3.24)

project(LanternTransfer VERSION 0.6.0 LANGUAGES CXX)

include(FetchContent)
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-3.2.10
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(SDL3)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(SDLTTF_VENDORED ON CACHE BOOL "" FORCE)
set(SDLTTF_HARFBUZZ OFF CACHE BOOL "" FORCE)
set(SDLTTF_PLUTOSVG OFF CACHE BOOL "" FORCE)
set(SDLTTF_SAMPLES OFF CACHE BOOL "" FORCE)
set(SDLTTF_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    SDL3_ttf
    GIT_REPOSITORY https://github.com/libsdl-org/SDL_ttf.git
    GIT_TAG release-3.2.2
    GIT_SHALLOW TRUE
    GIT_SUBMODULES external/freetype
)
FetchContent_MakeAvailable(SDL3_ttf)

add_library(lantern_transfer
    src/transfer.cpp
)
target_include_directories(lantern_transfer PUBLIC include)
if(WIN32)
    target_link_libraries(lantern_transfer PRIVATE ws2_32)
endif()

if(WIN32)
    add_executable(lantern WIN32 src/main.cpp src/ui.cpp)
    target_link_libraries(lantern PRIVATE shell32 ole32)
elseif(APPLE)
    add_executable(lantern MACOSX_BUNDLE src/main.cpp src/ui.cpp)
    set_target_properties(lantern PROPERTIES
        OUTPUT_NAME Lantern
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.github.lyllfrozen.lantern"
        MACOSX_BUNDLE_BUNDLE_NAME Lantern
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
else()
    add_executable(lantern src/main.cpp src/ui.cpp)
endif()
target_link_libraries(lantern PRIVATE
    lantern_transfer
    SDL3::SDL3-static
    SDL3_ttf::SDL3_ttf
)

if(BUILD_TESTING)
    add_executable(transfer_tests tests/transfer_tests.cpp)
    target_link_libraries(transfer_tests PRIVATE lantern_transfer)
    add_test(NAME transfer_tests COMMAND transfer_tests)
    set_tests_properties(transfer_tests PROPERTIES TIMEOUT 30)
endif()
