# virglrenderer 1.1 (OpenGL гостя virtio-gpu -> OpenGL/GLES хоста) и libepoxy 1.5.10 (загрузчик функций GL).
# Исходники — third_party/src, сгенерированные файлы — third_party/gen (gen_dispatch.py, u_format_table.py).
# Подключается из CMakeLists Android: include(.../third_party/virgl.cmake), затем target_link_libraries(... virgl).

set(TP_DIR ${CMAKE_CURRENT_LIST_DIR})
set(EPOXY_DIR ${TP_DIR}/src/libepoxy-1.5.10)
set(VIRGL_DIR ${TP_DIR}/src/virglrenderer-1.1.0/src)
set(TP_GEN ${TP_DIR}/gen)

if(ANDROID)
    set(TP_CFG ${TP_GEN}/android)
else()
    set(TP_CFG ${TP_GEN}/windows)
endif()

# ---- libepoxy ----
if(ANDROID)
    set(EPOXY_SOURCES
        ${EPOXY_DIR}/src/dispatch_common.c
        ${EPOXY_DIR}/src/dispatch_egl.c
        ${TP_GEN}/epoxy/gl_generated_dispatch.c
        ${TP_GEN}/epoxy/egl_generated_dispatch.c)
else()
    # Windows: OpenGL через WGL
    set(EPOXY_SOURCES
        ${EPOXY_DIR}/src/dispatch_common.c
        ${EPOXY_DIR}/src/dispatch_wgl.c
        ${TP_GEN}/epoxy/gl_generated_dispatch.c
        ${TP_GEN}/epoxy/wgl_generated_dispatch.c)
endif()

add_library(epoxy STATIC ${EPOXY_SOURCES})
target_include_directories(epoxy PUBLIC ${EPOXY_DIR}/include ${TP_GEN}/inc PRIVATE ${EPOXY_DIR}/src ${TP_CFG}/epoxy_cfg)
target_compile_options(epoxy PRIVATE -w -O2)
if(NOT ANDROID)
    # статическая библиотека: без __declspec(dllimport) у функций epoxy (clang под ABI MSVC определяет _MSC_VER)
    target_compile_definitions(epoxy PUBLIC "EPOXY_PUBLIC=extern")
endif()

# ---- virglrenderer (только vrend: OpenGL; venus/drm — потом) ----
file(GLOB VIRGL_MESA ${VIRGL_DIR}/mesa/util/*.c)
list(REMOVE_ITEM VIRGL_MESA ${VIRGL_DIR}/mesa/util/anon_file.c)

set(VIRGL_GALLIUM
    ${VIRGL_DIR}/gallium/auxiliary/util/u_format.c
    ${VIRGL_DIR}/gallium/auxiliary/util/u_texture.c
    ${VIRGL_DIR}/gallium/auxiliary/util/u_hash_table.c
    ${VIRGL_DIR}/gallium/auxiliary/util/u_debug_describe.c
    ${VIRGL_DIR}/gallium/auxiliary/cso_cache/cso_cache.c
    ${VIRGL_DIR}/gallium/auxiliary/cso_cache/cso_hash.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_dump.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_build.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_scan.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_info.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_parse.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_text.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_strings.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_sanity.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_iterate.c
    ${VIRGL_DIR}/gallium/auxiliary/tgsi/tgsi_util.c
    ${TP_GEN}/virgl/u_format_table.c)

set(VIRGL_CORE
    ${VIRGL_DIR}/iov.c
    ${VIRGL_DIR}/virgl_context.c
    ${VIRGL_DIR}/virgl_fence.c
    ${VIRGL_DIR}/virgl_resource.c
    ${VIRGL_DIR}/virgl_util.c
    ${VIRGL_DIR}/vrend_blitter.c
    ${VIRGL_DIR}/vrend_debug.c
    ${VIRGL_DIR}/vrend_decode.c
    ${VIRGL_DIR}/vrend_formats.c
    ${VIRGL_DIR}/vrend_object.c
    ${VIRGL_DIR}/vrend_renderer.c
    ${VIRGL_DIR}/vrend_shader.c
    ${VIRGL_DIR}/vrend_tweaks.c
    ${VIRGL_DIR}/vrend_winsys.c
    ${VIRGL_DIR}/virglrenderer.c)

if(NOT ANDROID)
    list(APPEND VIRGL_CORE ${VIRGL_DIR}/mman_win32.c)
endif()

add_library(virgl STATIC ${VIRGL_MESA} ${VIRGL_GALLIUM} ${VIRGL_CORE})
target_include_directories(virgl
    PUBLIC ${VIRGL_DIR} ${TP_GEN}/virgl
    PRIVATE ${TP_CFG}/virgl_cfg ${TP_CFG}/compat ${VIRGL_DIR}/mesa ${VIRGL_DIR}/mesa/compat ${VIRGL_DIR}/mesa/pipe ${VIRGL_DIR}/mesa/util
            ${VIRGL_DIR}/gallium/include ${VIRGL_DIR}/gallium/auxiliary ${VIRGL_DIR}/gallium/auxiliary/util
            ${VIRGL_DIR}/venus ${VIRGL_DIR}/drm)
target_compile_definitions(virgl PRIVATE HAVE_CONFIG_H=1)
target_compile_options(virgl PRIVATE -w -O2 -include ${TP_CFG}/virgl_cfg/config.h -std=gnu11)
if(NOT ANDROID)
    # раскладка битовых полей как у GCC (иначе ключи кэша блиттера не влезают в 64 бита)
    target_compile_options(virgl PRIVATE -mno-ms-bitfields)
endif()
target_link_libraries(virgl PUBLIC epoxy)
