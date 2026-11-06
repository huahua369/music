# CMakeList.txt: music 的 CMake 项目，在此处包括源代码并定义
# 项目特定的逻辑。
#
cmake_minimum_required(VERSION 3.24)

# 如果支持，请为 MSVC 编译器启用热重载。
if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

project(music VERSION 0.1.0 LANGUAGES C CXX)

# exe 图标需要 RC 编译器（MSVC 下由 Windows SDK 的 rc.exe 提供）。
if(WIN32)
    enable_language(RC)
endif()

set(MUSIC_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(MUSIC_IS_TOP_LEVEL ON)
else()
    set(MUSIC_IS_TOP_LEVEL OFF)
endif()

option(MUSIC_BUILD_TESTS "Build music tests" ${MUSIC_IS_TOP_LEVEL})

if(MSVC)
    add_compile_options(/utf-8)
else()
    add_compile_options(-finput-charset=UTF-8)
endif()

IF(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(platform_i)
    set(platform_dir x64)
ELSE()
    set(platform_i 32)
    set(platform_dir x86)
ENDIF()
if(CMAKE_BUILD_TYPE MATCHES "Debug")
    set(platform_dir "${platform_dir}d")
endif()

if(MUSIC_IS_TOP_LEVEL)
    set(EXECUTABLE_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/out/bin/${platform_dir})
    set(LIBRARY_OUTPUT_PATH ${EXECUTABLE_OUTPUT_PATH})
    LINK_DIRECTORIES(${EXECUTABLE_OUTPUT_PATH})
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ---- 依赖 ----
find_package(SDL3 CONFIG REQUIRED)

# 曲库持久化使用 JSON 文件（nlohmann-json，header-only），不引入 SQLite。
find_package(nlohmann_json CONFIG REQUIRED)

# 真实音频标签（ID3 / Vorbis Comment / MP4 / FLAC）由 TagLib 读取。
# 静态库在 INTERFACE_LINK_LIBRARIES 里引用 ZLIB::ZLIB，必须先解析该目标。
find_package(ZLIB REQUIRED)
find_package(taglib CONFIG REQUIRED)

# dr_libs 是 header-only：dr_wav / dr_mp3 / dr_flac。
find_path(DRLIBS_INCLUDE_DIR "dr_flac.h" REQUIRED)

# vgui：保留模式 GUI，作为 git 子模块放在 third_party/vgui。
# vgui 的 SDL3 后端依赖 OVG、HarfBuzz、Fontconfig、Vulkan 等，统一由 vcpkg 提供。
set(VGUI_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(VGUI_BUILD_EDITOR_KIT OFF CACHE BOOL "" FORCE)
set(VGUI_BUILD_CHART OFF CACHE BOOL "" FORCE)
set(VGUI_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/vgui EXCLUDE_FROM_ALL)

# ---- 可执行文件 ----
add_executable(music
    "src/music.cpp"
    "src/music.h"
    "src/audio/AudioEngine.cpp"
    "src/audio/AudioEngine.h"
    "src/audio/Decoder.cpp"
    "src/audio/Decoder.h"
    "src/playback/PlayQueue.cpp"
    "src/playback/PlayQueue.h"
    "src/library/MetadataReader.cpp"
    "src/library/MetadataReader.h"
    "src/library/CoverArt.cpp"
    "src/library/CoverArt.h"
    "src/library/LibraryService.cpp"
    "src/library/LibraryService.h"
    "src/ui/VguiHost.cpp"
    "src/ui/VguiHost.h")

target_compile_features(music PRIVATE cxx_std_23)
target_include_directories(music PRIVATE "${MUSIC_SOURCE_DIR}/src" ${DRLIBS_INCLUDE_DIR})
target_link_libraries(music PRIVATE SDL3::SDL3 vgui::vgui nlohmann_json::nlohmann_json TagLib::tag)

# exe 的 PE 图标资源（assets/icons/app.ico 由 music_icon_tool 生成）。
if(WIN32)
    target_sources(music PRIVATE "assets/app.rc")
endif()

# 图标生成器：与运行时窗口图标共用 src/ui/AppIcon.h，需要时手动构建：
#   cmake --build <build> --target music_icon_tool
add_executable(music_icon_tool EXCLUDE_FROM_ALL "tools/make_icon.cpp")
target_compile_features(music_icon_tool PRIVATE cxx_std_23)
target_include_directories(music_icon_tool PRIVATE "${MUSIC_SOURCE_DIR}/src")

# vcpkg 的 fontconfig 在 Windows 上没有编译默认配置路径；把它复制到可执行
# 文件旁，VguiHost 会在启动时通过 FONTCONFIG_FILE 指向该配置。
if(WIN32 AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
    set(MUSIC_FONTCONFIG_DIR "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/etc/fonts")
    if(EXISTS "${MUSIC_FONTCONFIG_DIR}")
        add_custom_command(TARGET music POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${MUSIC_FONTCONFIG_DIR}"
                "$<TARGET_FILE_DIR:music>/fonts"
            COMMENT "Copying fontconfig configuration")
    endif()
endif()

if(MSVC)
    target_compile_options(music PRIVATE /W4 /permissive-)
endif()

if(MUSIC_BUILD_TESTS)
    enable_testing()
endif()
