cmake_minimum_required(VERSION 3.18)
project(DimoboxWin LANGUAGES C CXX)
if(NOT MINGW OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use the x64 MinGW-w64 compiler")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(SDL2_ROOT "" CACHE PATH "SDL2 x86_64-w64-mingw32 directory")
if(NOT EXISTS "${SDL2_ROOT}/include/SDL2/SDL.h")
    message(FATAL_ERROR "Pass -DSDL2_ROOT=<path to SDL2 x86_64-w64-mingw32>")
endif()

file(GLOB LUA CONFIGURE_DEPENDS "${ROOT}/third_party/lua/src/*.c")
list(FILTER LUA EXCLUDE REGEX "/(lua|luac)\\.c$")
file(GLOB WASM CONFIGURE_DEPENDS "${ROOT}/third_party/wasm3/source/*.c")
list(FILTER WASM EXCLUDE REGEX "/m3_api_")
add_library(lua STATIC ${LUA})
add_library(wasm STATIC ${WASM})
target_compile_definitions(wasm PRIVATE M3_HAS_TAIL_CALL=0 d_m3VerboseErrorMessages=0)

file(GLOB CORE CONFIGURE_DEPENDS "${ROOT}/DimoboxCore/*.cpp")
add_executable(DimoboxCore ${CORE} env.c)
target_precompile_headers(DimoboxCore PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/compat.h>")
# mmsystem.h требует макрос far, а PcTest использует это слово как имя переменной.
set_source_files_properties("${ROOT}/DimoboxCore/PcHyper.cpp" "${ROOT}/DimoboxCore/PcProfile.cpp"
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_compile_options(DimoboxCore PRIVATE -fpermissive -Wno-unknown-pragmas)
target_compile_definitions(DimoboxCore PRIVATE WIN32_LEAN_AND_MEAN)
target_include_directories(DimoboxCore PRIVATE "${ROOT}/DimoboxCore" "${SDL2_ROOT}/include")
target_link_options(DimoboxCore PRIVATE -static -s -Wl,--stack,16777216)
target_link_libraries(DimoboxCore PRIVATE lua wasm "${SDL2_ROOT}/lib/libSDL2.dll.a"
    ws2_32 iphlpapi winmm winhttp wininet urlmon shell32 ole32 oleaut32 uuid gdi32 user32
    advapi32 comdlg32 comctl32 shlwapi uxtheme dwrite d2d1 opengl32 dwmapi dbghelp gdiplus
    windowscodecs mfplat mfreadwrite mfuuid atomic)
configure_file("${SDL2_ROOT}/bin/SDL2.dll" "${CMAKE_CURRENT_BINARY_DIR}/SDL2.dll" COPYONLY)

enable_language(RC)
set(MANAGER_DEPS env.c
    "${ROOT}/DimoboxCore/VmConfig.cpp"
    "${ROOT}/DimoboxCore/PcNetworkConfig.cpp"
    "${ROOT}/DimoboxCore/PcTap.cpp"
    "${ROOT}/DimoboxCore/DiskImage.cpp"
    "${ROOT}/DimoboxCore/Lang.cpp")
add_executable(DimoboxManager WIN32 manager.rc "${ROOT}/DimoboxManager/DimoboxManager.cpp" ${MANAGER_DEPS})
target_include_directories(DimoboxManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(DimoboxManager PRIVATE UNICODE _UNICODE)
target_link_options(DimoboxManager PRIVATE -municode -static -s)
set(MANAGER_LIBS comctl32 gdiplus uxtheme advapi32 comdlg32
    shell32 ole32 winhttp bcrypt uuid ws2_32)
target_link_libraries(DimoboxManager PRIVATE ${MANAGER_LIBS})

add_executable(LegacyDialogTest EXCLUDE_FROM_ALL legacy-dialog-test.cpp ${MANAGER_DEPS})
target_compile_definitions(LegacyDialogTest PRIVATE UNICODE _UNICODE)
target_compile_options(LegacyDialogTest PRIVATE -O0)
target_link_options(LegacyDialogTest PRIVATE -static)
target_link_libraries(LegacyDialogTest PRIVATE ${MANAGER_LIBS})
