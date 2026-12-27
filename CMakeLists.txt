cmake_minimum_required(VERSION 3.20)
project(Colibri LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)  # un solo .exe, sin instalar nada más

add_executable(Colibri WIN32 src/main.cpp src/video.cpp src/audio.cpp src/ring.cpp src/mp4.cpp res/app.rc)
target_compile_definitions(Colibri PRIVATE UNICODE _UNICODE _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000006)
target_link_libraries(Colibri PRIVATE d3d11 dxgi mfplat mf mfuuid ole32 oleaut32 uuid shell32 user32 gdi32 advapi32)

if(MSVC)
  string(REGEX REPLACE "/(EHsc|GR|O2|Ob2)" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
  target_sources(Colibri PRIVATE res/app.manifest)
  target_compile_definitions(Colibri PRIVATE _HAS_EXCEPTIONS=0)
  target_compile_options(Colibri PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /W4 /WX /O1 /GL /GR- /Gy /Gw /guard:cf>)
  target_link_options(Colibri PRIVATE /LTCG /OPT:REF /OPT:ICF /guard:cf /INCREMENTAL:NO)
else()  # MinGW-w64
  target_compile_options(Colibri PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Os -flto -Wall -Wextra -Wno-unknown-pragmas
    -Wno-missing-field-initializers -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections>)
  target_compile_options(Colibri PRIVATE $<$<COMPILE_LANGUAGE:RC>:-c65001>)
  target_link_options(Colibri PRIVATE -municode -static -s -flto -Wl,--gc-sections,--dynamicbase,--high-entropy-va,--nxcompat)
endif()
