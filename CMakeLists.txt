cmake_minimum_required(VERSION 3.22)
project(hyperroundcorners LANGUAGES C CXX)

if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "HyperRoundCorners requires Android arm64-v8a")
endif()

include(FetchContent)
set(CMAKE_TLS_VERIFY ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(Plugin.SymbolResolver OFF CACHE BOOL "Build Dobby's symbol resolver")
FetchContent_Declare(dobby
    URL https://codeload.github.com/JingMatrix/Dobby/tar.gz/05a09ac6807a6bb1726350e40ea4b127c1c79809
    URL_HASH SHA256=d8a8e8b6b3a07fe761dab3046e13f1ebaea6e40e9e3c65c71bab5370368f014d)
FetchContent_GetProperties(dobby)
if(NOT dobby_POPULATED)
    FetchContent_Populate(dobby)
    add_subdirectory("${dobby_SOURCE_DIR}" "${dobby_BINARY_DIR}" EXCLUDE_FROM_ALL)
endif()
target_compile_options(dobby_static PRIVATE
    $<$<COMPILE_LANGUAGE:C,CXX>:-mbranch-protection=standard>)

set(src_dir "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(exports "${src_dir}/exports.map")

add_library(xz_embedded STATIC
    "${src_dir}/xz/xz_crc32.c"
    "${src_dir}/xz/xz_crc64.c"
    "${src_dir}/xz/xz_dec_stream.c"
    "${src_dir}/xz/xz_dec_lzma2.c"
    "${src_dir}/xz/xz_dec_bcj.c")
target_include_directories(xz_embedded PUBLIC "${src_dir}/xz")
target_compile_options(xz_embedded PRIVATE -fvisibility=hidden -mbranch-protection=standard)

add_library(hyperroundcorners SHARED
    "${src_dir}/entry.cpp"
    "${src_dir}/hwui_hooks.cpp"
    "${src_dir}/hwui_profile.cpp"
    "${src_dir}/glass_normals.cpp"
    "${src_dir}/material_bloom.cpp"
    "${src_dir}/continuous_shape.cpp")
set_target_properties(hyperroundcorners PROPERTIES
    PREFIX ""
    OUTPUT_NAME "arm64-v8a"
    LINK_DEPENDS "${exports}")
target_include_directories(hyperroundcorners PRIVATE "${src_dir}")
target_compile_features(hyperroundcorners PRIVATE cxx_std_20)
target_compile_options(hyperroundcorners PRIVATE
    -Wall -Wextra -Werror -fvisibility=hidden -fvisibility-inlines-hidden
    -mbranch-protection=standard)
target_link_options(hyperroundcorners PRIVATE
    "LINKER:--exclude-libs,ALL"
    "LINKER:--version-script,${exports}")
target_link_libraries(hyperroundcorners PRIVATE dobby_static xz_embedded android log dl)

add_executable(system_packages "${src_dir}/system_packages.cpp")
target_compile_features(system_packages PRIVATE cxx_std_20)
target_compile_options(system_packages PRIVATE -Wall -Wextra -Werror -mbranch-protection=standard)
set_target_properties(system_packages PROPERTIES OUTPUT_NAME "system-packages")

add_executable(hwui_cache
    "${src_dir}/hwui_cache.cpp"
    "${src_dir}/hwui_profile.cpp")
target_compile_definitions(hwui_cache PRIVATE HRC_OFFLINE_CACHE_ONLY)
target_include_directories(hwui_cache PRIVATE "${src_dir}")
target_compile_features(hwui_cache PRIVATE cxx_std_20)
target_compile_options(hwui_cache PRIVATE
    -Wall -Wextra -Werror -fvisibility=hidden -fvisibility-inlines-hidden
    -mbranch-protection=standard)
target_link_libraries(hwui_cache PRIVATE xz_embedded)
set_target_properties(hwui_cache PROPERTIES OUTPUT_NAME "hwui-cache")

install(TARGETS hyperroundcorners LIBRARY DESTINATION zygisk)
install(TARGETS system_packages hwui_cache RUNTIME DESTINATION .)
install(FILES
    module/module.prop
    module/customize.sh
    module/post-fs-data.sh
    module/service.sh
    module/zn_modules.txt
    module/skip_mount
    DESTINATION .)
install(DIRECTORY module/webroot DESTINATION .)
install(FILES
    licenses/THIRD_PARTY_NOTICES
    licenses/Kyant-Shapes-Apache-2.0.txt
    licenses/XZ-Embedded-0BSD.txt
    licenses/ZYGISK_NOTICES
    DESTINATION licenses)
install(FILES "${dobby_SOURCE_DIR}/LICENSE" DESTINATION licenses RENAME Dobby-Apache-2.0.txt)
