cmake_minimum_required(VERSION 3.16)
project(rpi5_waveshare_lcd_joystick CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET cairo pangocairo libdrm libcurl)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_executable(lcdhat
  src/main.cpp
  src/app.cpp
  src/agents.cpp
  src/background.cpp
  src/config.cpp
  src/display.cpp
  src/draw.cpp
  src/input.cpp
  src/sysstats.cpp
  src/util.cpp)
target_link_libraries(lcdhat PRIVATE PkgConfig::DEPS nlohmann_json::nlohmann_json Threads::Threads)
target_compile_options(lcdhat PRIVATE -Wall -Wextra)

install(TARGETS lcdhat RUNTIME DESTINATION bin)
