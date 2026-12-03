cmake_minimum_required(VERSION 3.16)
project(atrium_shell VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra)

find_package(PkgConfig REQUIRED)
pkg_check_modules(X11 REQUIRED x11)
pkg_check_modules(XCOMPOSITE REQUIRED xcomposite)
pkg_check_modules(XRENDER REQUIRED xrender)
pkg_check_modules(XRANDR REQUIRED xrandr)
pkg_check_modules(XEXT REQUIRED xext)
pkg_check_modules(EGL REQUIRED egl)
pkg_check_modules(GL REQUIRED gl)
pkg_check_modules(PNG REQUIRED libpng)
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(FONTCONFIG REQUIRED fontconfig)
find_library(RT_LIB rt)

add_executable(atrium-shell
    src/main.cpp
    src/overlay.cpp
    src/apps.cpp
    src/app_gl.cpp
    src/backdrop.cpp
    src/wintex.cpp
    src/launch.cpp
    src/text.cpp
    src/windows.cpp
    src/preview.cpp
    src/menu.cpp
    src/launchpad.cpp
    src/ccicon.cpp
    src/control_center.cpp
    src/stage.cpp
    src/pins.cpp
    src/settings.cpp
    src/topbar.cpp
)

# The helper owns its own X connection and publishes frames in shared memory.
add_executable(atrium-shell-capture src/capture_helper.cpp)
target_link_libraries(atrium-shell-capture PRIVATE ${X11_LIBRARIES} Xext Xdamage xcb /usr/lib/x86_64-linux-gnu/libX11-xcb.so.1)
target_link_directories(atrium-shell-capture PRIVATE ${X11_LIBRARY_DIRS})
target_include_directories(atrium-shell-capture PRIVATE ${X11_INCLUDE_DIRS})
target_link_libraries(atrium-shell-capture PRIVATE rt)

target_include_directories(atrium-shell PRIVATE
    src
    ${X11_INCLUDE_DIRS}
    ${XCOMPOSITE_INCLUDE_DIRS}
    ${XRENDER_INCLUDE_DIRS}
    ${XRANDR_INCLUDE_DIRS}
    ${XEXT_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${GL_INCLUDE_DIRS}
    ${PNG_INCLUDE_DIRS}
    ${FREETYPE_INCLUDE_DIRS}
    ${FONTCONFIG_INCLUDE_DIRS}
)

target_link_libraries(atrium-shell PRIVATE

    ${X11_LIBRARIES}
    ${XCOMPOSITE_LIBRARIES}
    ${XRENDER_LIBRARIES}
    ${XRANDR_LIBRARIES}
    ${XEXT_LIBRARIES}
    Xdamage
    xcb
    /usr/lib/x86_64-linux-gnu/libX11-xcb.so.1
    ${EGL_LIBRARIES}
    ${GL_LIBRARIES}
    ${PNG_LIBRARIES}
    ${FREETYPE_LIBRARIES}
    ${FONTCONFIG_LIBRARIES}
)

target_link_directories(atrium-shell PRIVATE
    ${X11_LIBRARY_DIRS}
    ${XCOMPOSITE_LIBRARY_DIRS}
    ${XRENDER_LIBRARY_DIRS}
    ${XRANDR_LIBRARY_DIRS}
    ${XEXT_LIBRARY_DIRS}
    ${EGL_LIBRARY_DIRS}
    ${GL_LIBRARY_DIRS}
    ${PNG_LIBRARY_DIRS}
    ${FREETYPE_LIBRARY_DIRS}
    ${FONTCONFIG_LIBRARY_DIRS}
)

# Shaders are read at runtime from ./shaders (repo root) — copy them next to the binary too.
add_custom_command(TARGET atrium-shell POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/shaders
        $<TARGET_FILE_DIR:atrium-shell>/shaders
)
