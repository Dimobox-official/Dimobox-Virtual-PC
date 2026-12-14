cmake_minimum_required(VERSION 3.18)

# Dimobox для Android: ядро эмулятора (те же исходники, что и на Windows) + свой фронтенд
# (ANativeWindow для кадра, AAudio для звука, JNI для ввода). SDL не нужен.
project(dimobox_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

get_filename_component(CORE_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../DimoboxCore" ABSOLUTE)
set(ANDROID_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

file(GLOB CORE_ALL CONFIGURE_DEPENDS "${CORE_SRC_DIR}/*.cpp")

# только Windows (окно SDL, GDI+, события менеджера, профилировщик) и тесты
set(CORE_EXCLUDE
    DimoboxCore.cpp PcFrontend.cpp PcControlBar.cpp PcHostControl.cpp SDLWindow.cpp
    SoundOutput.cpp Display.cpp DimoGui.cpp PcProfile.cpp PcFuzz.cpp PcFuzz64.cpp PcTest.cpp
    AssemblerTest.cpp BiosSetupTest.cpp CpuTest.cpp ExecutableTest.cpp FileSystemTest.cpp
    ShellTest.cpp X86Test.cpp
)

set(CORE_SOURCES "")
foreach(f ${CORE_ALL})
    get_filename_component(n "${f}" NAME)
    list(FIND CORE_EXCLUDE "${n}" idx)
    if(idx EQUAL -1)
        list(APPEND CORE_SOURCES "${f}")
    endif()
endforeach()

add_library(dimobox SHARED
    ${CORE_SOURCES}
    ${ANDROID_SRC_DIR}/AndroidCompat.cpp
    ${ANDROID_SRC_DIR}/AndroidMain.cpp
)

target_include_directories(dimobox PRIVATE ${ANDROID_SRC_DIR}/compat ${CORE_SRC_DIR} ${ANDROID_SRC_DIR})

target_compile_definitions(dimobox PRIVATE _CRT_SECURE_NO_WARNINGS DIMOBOX_ANDROID=1)

target_compile_options(dimobox PRIVATE
    -include ${ANDROID_SRC_DIR}/AndroidCompat.h
    -O3 -flto=thin -fomit-frame-pointer -fexceptions -frtti
    -fno-strict-aliasing
    -Wno-unknown-pragmas -Wno-unused-variable -Wno-unused-function -Wno-unused-parameter
    -Wno-unused-private-field -Wno-unused-but-set-variable -Wno-missing-field-initializers
    -Wno-format -Wno-sign-compare -Wno-deprecated-declarations -Wno-switch
    -Wno-microsoft-cast -Wno-invalid-offsetof -Wno-unused-value -Wno-parentheses
    -Wno-c++11-narrowing -Wno-writable-strings -Wno-shift-op-parentheses
)

# #pragma comment(lib, ...) из исходников Windows не нужен
target_link_options(dimobox PRIVATE -flto=thin -O3 -Wl,--no-dependent-libraries -Wl,--gc-sections -Wl,--icf=all)

# 3D virtio-gpu: virglrenderer + libepoxy (third_party, своя сборка CMake), контексты EGL/GLES 3.x
include(${CORE_SRC_DIR}/../third_party/virgl.cmake)
target_compile_definitions(dimobox PRIVATE DIMOBOX_VIRGL=1)
target_link_libraries(dimobox PRIVATE virgl log android EGL GLESv2)

# PGO: профиль снят на телефоне (POCO F6 Pro, загрузка Windows XP) — компилятор раскладывает горячие ветки
# интерпретатора. Обновить: собрать dimocli с -DDIMOBOX_PGO_GEN=ON, прогнать на телефоне, llvm-profdata merge.
set(DIMOBOX_PROFDATA "${ANDROID_SRC_DIR}/pgo/dimobox.profdata")
if(EXISTS "${DIMOBOX_PROFDATA}" AND NOT DIMOBOX_PGO_GEN)
    target_compile_options(dimobox PRIVATE -fprofile-use=${DIMOBOX_PROFDATA}
        -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-profile-instr-missing -Wno-backend-plugin)
endif()

# dimocli: ядро без окна для замеров на телефоне через adb (собирается только с -DDIMOBOX_CLI=ON)
if(DIMOBOX_CLI)
    add_executable(dimocli ${CORE_SOURCES} ${ANDROID_SRC_DIR}/AndroidCompat.cpp ${ANDROID_SRC_DIR}/BenchMain.cpp)
    target_include_directories(dimocli PRIVATE ${ANDROID_SRC_DIR}/compat ${CORE_SRC_DIR} ${ANDROID_SRC_DIR})
    target_compile_definitions(dimocli PRIVATE _CRT_SECURE_NO_WARNINGS DIMOBOX_ANDROID=1)
    get_target_property(DIMOBOX_OPTS dimobox COMPILE_OPTIONS)
    target_compile_options(dimocli PRIVATE ${DIMOBOX_OPTS} -g)
    target_link_options(dimocli PRIVATE -flto=thin -O3 -Wl,--no-dependent-libraries)
    target_compile_definitions(dimocli PRIVATE DIMOBOX_VIRGL=1)
    target_link_libraries(dimocli PRIVATE virgl log android EGL GLESv2)
endif()

# PGO для dimocli: -DDIMOBOX_PGO_GEN=ON — сборка со счётчиками (профиль пишется на телефоне в /data/local/tmp/dimo/pgo)
if(DIMOBOX_CLI AND DIMOBOX_PGO_GEN)
    target_compile_options(dimocli PRIVATE -fprofile-generate=/data/local/tmp/dimo/pgo)
    target_link_options(dimocli PRIVATE -fprofile-generate=/data/local/tmp/dimo/pgo)
endif()
