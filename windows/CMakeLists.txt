cmake_minimum_required(VERSION 3.20)
project(NothingCastReceiver LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(NothingCastReceiver WIN32
    src/main.cpp
    src/crypto.cpp
    src/qr.cpp
    src/network.cpp
    src/audio_renderer.cpp
    src/video_decoder.cpp
    res/app.rc
)

target_include_directories(NothingCastReceiver PRIVATE src)

target_compile_definitions(NothingCastReceiver PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(NothingCastReceiver PRIVATE /W3 /O2 /EHsc /utf-8 /permissive-)
endif()

target_link_libraries(NothingCastReceiver PRIVATE
    d3d11
    dxgi
    d2d1
    dwrite
    mfplat
    mfuuid
    mf
    mfreadwrite
    wmcodecdspuuid
    ole32
    mmdevapi
    avrt
    ws2_32
    iphlpapi
    bcrypt
    crypt32
    dnsapi
    dwmapi
    shcore
    user32
    gdi32
)
