cmake_minimum_required(VERSION 3.20)
project(Chroma VERSION 1.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

include(GNUInstallDirs)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets PrintSupport Network Qml)
find_package(ZLIB REQUIRED)

file(GLOB CORE_SOURCES src/*.cpp src/*.h)
list(REMOVE_ITEM CORE_SOURCES ${CMAKE_SOURCE_DIR}/src/main.cpp)

add_library(chromacore STATIC ${CORE_SOURCES})
target_include_directories(chromacore PUBLIC src)
target_link_libraries(chromacore PUBLIC Qt6::Widgets Qt6::PrintSupport Qt6::Network Qt6::Qml ZLIB::ZLIB)
target_compile_options(chromacore PRIVATE -Wall -Wno-unused-parameter)

add_executable(chroma src/main.cpp data/chroma.qrc)          # app icon embedded for the window
target_link_libraries(chroma PRIVATE chromacore)
if(NOT WIN32)
  set_target_properties(chroma PROPERTIES ENABLE_EXPORTS ON)   # a crash's backtrace (in the log) names Chroma's functions
endif()

# Installing over a Chroma that is running: the old files are removed first, never written over. A program keeps
# running from what it loaded (the old file lives on until it closes), where overwriting a plugin it has loaded
# crashes it; and a copy that failed halfway cannot be left looking "up to date".
install(CODE [[
  file(GLOB _old "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/bin/chroma" "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/chroma/plugins/*")
  if(_old)
    file(REMOVE ${_old})
  endif()
]])

# ---- plugins (only need src/pluginapi.h and Qt)
function(chroma_plugin name)
  add_library(${name} MODULE ${ARGN})
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(${name} PRIVATE Qt6::Widgets)
  set_target_properties(${name} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/plugins)
  install(TARGETS ${name} LIBRARY DESTINATION lib/chroma/plugins)
endfunction()

option(CHROMA_EXAMPLE_PLUGINS "Build the example plugins in plugins/examples" ON)
if(CHROMA_EXAMPLE_PLUGINS)
  chroma_plugin(hello plugins/examples/hello/hello.cpp plugins/examples/hello/hello.h)
  chroma_plugin(histogram plugins/examples/histogram/histogram.cpp plugins/examples/histogram/histogram.h)
  chroma_plugin(exportlayers plugins/examples/exportlayers/exportlayers.cpp plugins/examples/exportlayers/exportlayers.h)
endif()

# 3D model preview (bundled plugin)
option(CHROMA_MODELVIEW "Build the 3D model preview plugin in plugins/modelview" ON)
if(CHROMA_MODELVIEW)
  set(MODELVIEW_CORE plugins/modelview/meshio.cpp plugins/modelview/meshrender.cpp plugins/modelview/convert.cpp
      plugins/modelview/convert.h)
  chroma_plugin(modelview ${MODELVIEW_CORE} plugins/modelview/modelview.cpp plugins/modelview/modelview.h)
  target_link_libraries(modelview PRIVATE ZLIB::ZLIB)               # compressed FBX arrays
endif()

option(CHROMA_TESTS "Build the headless self-test" ON)
if(CHROMA_TESTS)
  # the command API and LAN sessions, without a window
  add_executable(chroma_api_tests tests/test_api.cpp)
  target_link_libraries(chroma_api_tests PRIVATE chromacore)
  add_executable(chroma_selftest tests/selftest.cpp)
  target_link_libraries(chroma_selftest PRIVATE chromacore)
  if(CHROMA_EXAMPLE_PLUGINS)
    target_compile_definitions(chroma_selftest PRIVATE CHROMA_HAVE_EXAMPLES)
    add_dependencies(chroma_selftest hello histogram exportlayers)
  endif()
  if(CHROMA_MODELVIEW)
    target_sources(chroma_selftest PRIVATE ${MODELVIEW_CORE})
    target_include_directories(chroma_selftest PRIVATE plugins/modelview)
    target_compile_definitions(chroma_selftest PRIVATE CHROMA_HAVE_MODELVIEW)
    add_dependencies(chroma_selftest modelview)
  endif()
endif()

# Plugins developed outside this repository: any plugins/<name>/CMakeLists.txt is picked up
# (plugins/examples is built above). They can use chroma_plugin() and extend the self-test.
file(GLOB LOCAL_PLUGIN_LISTS ${CMAKE_SOURCE_DIR}/plugins/*/CMakeLists.txt)
foreach(list ${LOCAL_PLUGIN_LISTS})
  get_filename_component(dir ${list} DIRECTORY)
  add_subdirectory(${dir})
endforeach()

install(TARGETS chroma RUNTIME DESTINATION bin)
# the command-line client (and Python module) for the API, see API.md
install(PROGRAMS tools/chroma_api.py DESTINATION bin RENAME chroma-api)

# desktop integration: launcher, "Open With" for image types, app icon
configure_file(data/chroma.desktop.in ${CMAKE_BINARY_DIR}/chroma.desktop @ONLY)
install(FILES ${CMAKE_BINARY_DIR}/chroma.desktop DESTINATION share/applications)
install(FILES data/chroma.png DESTINATION share/icons/hicolor/512x512/apps)
# refresh the desktop's caches so the app and its icon show up right away (skipped when packaging with DESTDIR)
install(CODE [[
  if("$ENV{DESTDIR}" STREQUAL "")
    set(share "${CMAKE_INSTALL_PREFIX}/share")
    # an icon left by an earlier version would be preferred to the new one (an SVG wins over a PNG)
    file(REMOVE "${share}/icons/hicolor/scalable/apps/chroma.svg")
    find_program(UDD update-desktop-database)
    find_program(GUIC gtk-update-icon-cache)
    find_program(KSYCOCA kbuildsycoca6)
    if(UDD)
      execute_process(COMMAND ${UDD} -q "${share}/applications")
    endif()
    # GTK's cache: rebuilt even where the folder has no index.theme (as ~/.local's), else a stale one hides the icon
    if(GUIC AND EXISTS "${share}/icons/hicolor")
      execute_process(COMMAND ${GUIC} -q -t -f "${share}/icons/hicolor")
    endif()
    # KDE remembers the icons it looked up: let it look again
    file(TOUCH_NOCREATE "${share}/icons/hicolor")
    if(DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/.cache/icon-cache.kcache")
      file(REMOVE "$ENV{HOME}/.cache/icon-cache.kcache")
    endif()
    if(KSYCOCA)
      execute_process(COMMAND ${KSYCOCA} OUTPUT_QUIET ERROR_QUIET)
    endif()
  endif()
]])
