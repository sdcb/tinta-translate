cmake_minimum_required(VERSION 3.20)
project(TintaTranslate VERSION 1.0.0 LANGUAGES C RC)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(TINTA_TRANSLATE_BUILD_TESTS "Build unit tests" ON)

set(TINTA_CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/tinta-core)
add_library(tinta_core STATIC
    ${TINTA_CORE_DIR}/vendor/md4c/src/md4c.c
    ${TINTA_CORE_DIR}/vendor/md4c/src/entity.c
    ${TINTA_CORE_DIR}/src/app.c
    ${TINTA_CORE_DIR}/src/control.c
    ${TINTA_CORE_DIR}/src/control_api.c
    ${TINTA_CORE_DIR}/src/control_document.c
    ${TINTA_CORE_DIR}/src/control_input.c
    ${TINTA_CORE_DIR}/src/core.c
    ${TINTA_CORE_DIR}/src/document.c
    ${TINTA_CORE_DIR}/src/editor.c
    ${TINTA_CORE_DIR}/src/editor_document.c
    ${TINTA_CORE_DIR}/src/markdown.c
    ${TINTA_CORE_DIR}/src/renderer.c
    ${TINTA_CORE_DIR}/src/stream_async.c
    ${TINTA_CORE_DIR}/src/themes.c
    ${TINTA_CORE_DIR}/src/win32_utils.c
    ${TINTA_CORE_DIR}/src/uia_stub.c)
target_include_directories(tinta_core BEFORE PRIVATE
    ${TINTA_CORE_DIR}/src/internal
    ${TINTA_CORE_DIR}/vendor/md4c/src)
target_include_directories(tinta_core PUBLIC ${TINTA_CORE_DIR}/include)
target_compile_definitions(tinta_core PRIVATE
    UNICODE _UNICODE TINTA_CORE_BUILD _CRT_SECURE_NO_WARNINGS
    TINTA_ENABLE_UIA=0 TINTA_ENABLE_MERMAID=0 TINTA_ENABLE_SYNTAX=0
    TINTA_ENABLE_REMOTE_IMAGES=0 TINTA_ENABLE_LOCAL_IMAGES=0
    TINTA_ENABLE_SVG=0 TINTA_ENABLE_MATH=0)
target_link_libraries(tinta_core PRIVATE
    d2d1 dwrite imm32 advapi32 shell32 shlwapi)

add_library(cjson STATIC vendor/cjson/cJSON.c)
target_include_directories(cjson PUBLIC vendor/cjson)
target_compile_definitions(cjson PRIVATE CJSON_HIDE_SYMBOLS)

add_executable(tinta_translate WIN32
    src/main.c src/config.c src/settings_dialog.c src/history.c src/llm.c
    src/translation.c src/util.c src/app.rc)
set_source_files_properties(src/app.rc PROPERTIES
    OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest;${CMAKE_CURRENT_SOURCE_DIR}/src/AppIcon.ico")
target_include_directories(tinta_translate PRIVATE src)
target_compile_definitions(tinta_translate PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_link_libraries(tinta_translate PRIVATE
    tinta_core cjson comctl32 winhttp crypt32 shell32 ole32 shlwapi)

if(MSVC)
    set_property(TARGET tinta_core cjson tinta_translate PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    target_compile_options(tinta_core PRIVATE /utf-8 /W4 /WX)
    target_compile_options(cjson PRIVATE /utf-8 /W3)
    target_compile_options(tinta_translate PRIVATE /utf-8 /W4 /WX)
    target_link_options(tinta_translate PRIVATE /MANIFEST:NO)
    set_source_files_properties(${TINTA_CORE_DIR}/vendor/md4c/src/md4c.c
        PROPERTIES COMPILE_OPTIONS /W0)
elseif(MINGW)
    target_link_options(tinta_translate PRIVATE -municode)
endif()

install(TARGETS tinta_translate RUNTIME DESTINATION .)
install(FILES README.md THIRD_PARTY_NOTICES.md DESTINATION .)

if(TINTA_TRANSLATE_BUILD_TESTS)
    enable_testing()
    add_executable(tinta_translate_tests
        tests/tests.c src/util.c src/config.c src/history.c src/translation.c)
    target_include_directories(tinta_translate_tests PRIVATE src)
    target_compile_definitions(tinta_translate_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
    target_link_libraries(tinta_translate_tests PRIVATE cjson crypt32 shell32 ole32)
    if(MSVC)
        set_property(TARGET tinta_translate_tests PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        target_compile_options(tinta_translate_tests PRIVATE /utf-8 /W4 /WX)
    elseif(MINGW)
        target_link_options(tinta_translate_tests PRIVATE -municode)
    endif()
    add_test(NAME tinta_translate_tests COMMAND tinta_translate_tests)

    add_executable(tinta_translate_api_smoke
        tests/api_smoke.c src/llm.c src/config.c src/translation.c
        src/util.c src/app.rc)
    target_include_directories(tinta_translate_api_smoke PRIVATE src)
    target_compile_definitions(tinta_translate_api_smoke PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(tinta_translate_api_smoke PRIVATE
        cjson winhttp crypt32 comctl32 shell32 ole32)
    if(MSVC)
        set_property(TARGET tinta_translate_api_smoke PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        target_compile_options(tinta_translate_api_smoke PRIVATE /utf-8 /W4 /WX)
        target_link_options(tinta_translate_api_smoke PRIVATE /MANIFEST:NO)
    elseif(MINGW)
        target_link_options(tinta_translate_api_smoke PRIVATE -municode)
    endif()
endif()
