cmake_minimum_required(VERSION 3.21)
project(KodiWebWindows LANGUAGES C CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build KodiWeb with the x64 MSVC toolchain.")
endif()

set(CEF_ROOT "" CACHE PATH "Directory of the Windows x64 CEF minimal distribution")
set(KODI_SDK "" CACHE PATH "Include directory of the patched Kodi 21.3 SDK")
set(repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(browser "${repo}/cefbrowser/script.cefbrowser")
set(host "${repo}/cefbrowser/cefhost")

if(NOT EXISTS "${KODI_SDK}/kodi/AddonBase.h" OR
   NOT EXISTS "${CEF_ROOT}/Release/libcef.lib" OR
   NOT EXISTS "${CEF_ROOT}/Release/bootstrapc.exe")
  message(FATAL_ERROR "Set KODI_SDK and CEF_ROOT to the patched Kodi SDK and Windows CEF distribution.")
endif()
file(STRINGS "${CEF_ROOT}/include/cef_api_versions.h" cef_api
     REGEX "^#define CEF_API_VERSION_LAST CEF_API_VERSION_[0-9]+$")
string(REGEX REPLACE "^.*CEF_API_VERSION_([0-9]+)$" "\\1" cef_api "${cef_api}")
if(NOT cef_api MATCHES "^[0-9]+$")
  message(FATAL_ERROR "Could not read the CEF API version.")
endif()

add_library(cefhost_texture STATIC "${host}/win_texture.cpp")
target_compile_features(cefhost_texture PRIVATE cxx_std_17)
target_compile_definitions(cefhost_texture PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(cefhost_texture PRIVATE d3d11)

add_library(cefhost SHARED "${host}/cefhost.c")
set_target_properties(cefhost PROPERTIES C_STANDARD 17 C_STANDARD_REQUIRED YES)
target_include_directories(cefhost PRIVATE "${CEF_ROOT}")
target_compile_definitions(cefhost PRIVATE CEF_API_VERSION=${cef_api} WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(cefhost PRIVATE /experimental:c11atomics)
target_link_libraries(cefhost PRIVATE "${CEF_ROOT}/Release/libcef.lib" user32 cefhost_texture)

add_library(script.cefbrowser SHARED "${browser}/src/addon.cpp")
target_include_directories(script.cefbrowser PRIVATE "${KODI_SDK}" "${host}")
target_compile_features(script.cefbrowser PRIVATE cxx_std_17)
target_compile_definitions(script.cefbrowser PRIVATE TARGET_WINDOWS WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(script.cefbrowser PRIVATE ws2_32 d3d11 d3dcompiler)

add_library(inputstream.cefbridge SHARED "${repo}/inputstream.cefbridge/src/main.cpp")
target_include_directories(inputstream.cefbridge PRIVATE "${KODI_SDK}" "${repo}/cef-patches/kodi")
target_compile_features(inputstream.cefbridge PRIVATE cxx_std_17)
target_compile_definitions(inputstream.cefbridge PRIVATE TARGET_WINDOWS WIN32_LEAN_AND_MEAN NOMINMAX)

set(browser_path "addons/script.cefbrowser")
install(TARGETS script.cefbrowser RUNTIME DESTINATION "${browser_path}")
install(TARGETS cefhost RUNTIME DESTINATION "${browser_path}/cef")
install(FILES "${CEF_ROOT}/Release/bootstrapc.exe"
        DESTINATION "${browser_path}/cef" RENAME cefhost.exe)
install(DIRECTORY "${CEF_ROOT}/Release/" DESTINATION "${browser_path}/cef"
        FILES_MATCHING PATTERN "*.dll" PATTERN "*.bin" PATTERN "*.json"
        PATTERN "cefhost.dll" EXCLUDE)
install(DIRECTORY "${CEF_ROOT}/Resources/" DESTINATION "${browser_path}/cef")
install(FILES "${CEF_ROOT}/LICENSE.txt" "${CEF_ROOT}/CREDITS.html"
        DESTINATION "${browser_path}/cef")
install(FILES "${browser}/addon.xml" "${browser}/default.py" DESTINATION "${browser_path}")
install(DIRECTORY "${browser}/resources" DESTINATION "${browser_path}")
install(DIRECTORY "${repo}/cefbrowser/webinterface.cefbrowser/"
        DESTINATION "addons/webinterface.cefbrowser"
        FILES_MATCHING PATTERN "*.xml" PATTERN "*.html" PATTERN "*.json" PATTERN "*.png")
install(TARGETS inputstream.cefbridge RUNTIME DESTINATION "addons/inputstream.cefbridge")
install(FILES "${repo}/inputstream.cefbridge/addon.xml" DESTINATION "addons/inputstream.cefbridge")
