cmake_minimum_required(VERSION 3.20)
project(sysmon CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# vcpkg packages: cpp-httplib  nlohmann-json
find_package(httplib CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

# WIN32 hides the console window (tray-only app)
add_executable(sysmon WIN32 sysmon.cpp resources/sysmon.rc)

target_link_libraries(sysmon PRIVATE
    httplib::httplib
    nlohmann_json::nlohmann_json
    pdh
    shell32
)

# Release: optimise and strip symbols
target_compile_options(sysmon PRIVATE $<$<CONFIG:Release>:/O2 /GL>)
target_link_options(sysmon   PRIVATE $<$<CONFIG:Release>:/LTCG>)

# Copy exe and brotli DLLs to project root after build
add_custom_command(TARGET sysmon POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:sysmon>
        "${CMAKE_SOURCE_DIR}/sysmon.exe"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/$<CONFIG>/brotlicommon.dll"
        "${CMAKE_SOURCE_DIR}/brotlicommon.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/$<CONFIG>/brotlidec.dll"
        "${CMAKE_SOURCE_DIR}/brotlidec.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/$<CONFIG>/brotlienc.dll"
        "${CMAKE_SOURCE_DIR}/brotlienc.dll"
    COMMENT "Copying build output to project root"
)
