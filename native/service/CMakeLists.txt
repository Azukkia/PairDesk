# PairDesk system service (Windows): see service.cpp.
#
#   cmake -S native/service -B out/service -A x64
#   cmake --build out/service --config Release
#
# Produces PairDeskService.exe, linked with the static C++ runtime.

cmake_minimum_required(VERSION 3.20)
project(pairdesk_service LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "The PairDesk service is a Windows service")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(WIN32 UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)

add_executable(pairdesk_service service.cpp)
set_target_properties(pairdesk_service PROPERTIES OUTPUT_NAME PairDeskService)
target_compile_options(pairdesk_service PRIVATE /W4)
target_link_libraries(pairdesk_service PRIVATE d3d11 dxgi advapi32 user32 bcrypt wtsapi32)
