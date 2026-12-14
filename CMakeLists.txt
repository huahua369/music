# CMakeList.txt: music 的 CMake 项目，在此处包括源代码并定义
# 项目特定的逻辑。
#
cmake_minimum_required(VERSION 3.24)

# 如果支持，请为 MSVC 编译器启用热重载。
if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

project(music VERSION 0.2.0 LANGUAGES C CXX)

if(WIN32)
    if(NOT CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64"
       OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
        message(FATAL_ERROR "music supports only Windows x64. Use an x64 developer shell and an x64 preset.")
    endif()
    # exe 图标需要 RC 编译器（MSVC 下由 Windows SDK 的 rc.exe 提供）。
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

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(platform_dir x64)
else()
    # 仅保留非 Windows 实验构建的原目录布局。
    set(platform_dir x86)
endif()
if(CMAKE_BUILD_TYPE MATCHES "Debug")
    set(platform_dir "${platform_dir}d")
endif()

if(MUSIC_IS_TOP_LEVEL)
    set(EXECUTABLE_OUTPUT_PATH ${PROJECT_SOURCE_DIR}/out/bin/${platform_dir})
    set(LIBRARY_OUTPUT_PATH ${EXECUTABLE_OUTPUT_PATH})
    LINK_DIRECTORIES(${EXECUTABLE_OUTPUT_PATH})
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Debug 默认带 /RTC1，而它和 /O2 互斥（D8016），会让下面给 LibraryService
# 单独开优化的做法失效；/RTC- 也覆盖不掉已经出现的 /RTC1。这里从 Debug
# 的默认 flag 里去掉 /RTC1 —— 代价是失去「未初始化局部变量」的运行时检查，
# 换来的是大曲库加载在 Debug 下也能秒开。
if(MSVC)
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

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

# Opus 用 opusfile（内部带 libopus + libogg）：提供流式读取、seek 与
# 面向 float 的交错立体声输出，省掉自己拼 Ogg 页。
find_package(OpusFile CONFIG REQUIRED)

# vgui：保留模式 GUI，作为 git 子模块放在 third_party/vgui。
# vgui 的 SDL3 后端依赖 OVG、HarfBuzz、Fontconfig、Vulkan 等，统一由 vcpkg 提供。
set(VGUI_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
# 设置页的桌面歌词配色使用 vgui 自带的拾色器（vgui_editor_color_picker），
# 它位于 editor kit 中；只用到颜色选择，其它编辑器控件不参与业务代码。
set(VGUI_BUILD_EDITOR_KIT ON CACHE BOOL "" FORCE)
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
    "src/audio/MidiFile.cpp"
    "src/audio/MidiFile.h"
    "src/audio/MidiSynth.cpp"
    "src/audio/MidiSynth.h"
    "src/audio/MidiBackend.h"
    "src/audio/MidiTuning.cpp"
    "src/audio/MidiTuning.h"
    "src/audio/AlgoSynth.cpp"
    "src/audio/AlgoSynth.h"
    "src/audio/AlgoMidiRenderer.cpp"
    "src/audio/AlgoMidiRenderer.h"
    "src/audio/Dsp.cpp"
    "src/audio/Dsp.h"
    "src/audio/Spectrum.cpp"
    "src/audio/Spectrum.h"
    "src/audio/Waveform.cpp"
    "src/audio/Waveform.h"
    "src/playback/PlayQueue.cpp"
    "src/playback/PlayQueue.h"
    "src/playback/PlaybackStore.cpp"
    "src/playback/PlaybackStore.h"
    "src/playback/PlaylistIO.cpp"
    "src/playback/PlaylistIO.h"
    "src/library/MetadataReader.cpp"
    "src/library/MetadataReader.h"
    "src/library/MidiMetadata.cpp"
    "src/library/MidiMetadata.h"
    "src/library/CoverArt.cpp"
    "src/library/CoverArt.h"
    "src/library/Lyrics.cpp"
    "src/library/Lyrics.h"
    "src/library/LibraryService.cpp"
    "src/library/LibraryService.h"
    "src/ui/VguiHost.cpp"
    "src/ui/VguiHost.h"
    "src/ui/DesktopLyrics.cpp"
    "src/ui/DesktopLyrics.h"
    "src/ui/LyricHighlight.h"
    "src/ui/CrashDump.cpp"
    "src/ui/CrashDump.h"
    "src/ui/Smtc.cpp"
    "src/ui/Smtc.h")

target_compile_features(music PRIVATE cxx_std_23)
# vgui 的 mapView.h 暴露了动态加载系统 ICU 的封装（歌词 RTL 方向等），
# 主程序只 include 声明，不链接 ICU 静态库。
target_include_directories(music PRIVATE "${MUSIC_SOURCE_DIR}/src" "${MUSIC_SOURCE_DIR}/third_party/vgui/backends" ${DRLIBS_INCLUDE_DIR})
target_link_libraries(music PRIVATE SDL3::SDL3 vgui::vgui vgui::editor_kit nlohmann_json::nlohmann_json TagLib::tag OpusFile::opusfile ZLIB::ZLIB)

# exe 的 PE 图标资源（assets/icons/app.ico 由 music_icon_tool 生成）。
if(WIN32)
    target_sources(music PRIVATE "assets/app.rc")
    # SHA-256 校验默认音色（midi-runtime/default.sf3），只用系统 BCrypt。
    target_link_libraries(music PRIVATE bcrypt)
endif()

# 图标生成器：与运行时窗口图标共用 src/ui/AppIcon.h，需要时手动构建：
#   cmake --build <build> --target music_icon_tool
add_executable(music_icon_tool EXCLUDE_FROM_ALL "tools/make_icon.cpp")
target_compile_features(music_icon_tool PRIVATE cxx_std_23)
target_include_directories(music_icon_tool PRIVATE "${MUSIC_SOURCE_DIR}/src")

if(MSVC)
    target_compile_options(music PRIVATE /W4 /permissive-)

    # 发布版隐藏控制台（GUI 子系统）；wmain 入口需显式指定 CRT 启动函数。
    # 自测输出经 AttachConsole/AllocConsole 自动恢复（见 wmain）。
    # 用 WIN32_EXECUTABLE 属性而不是 /SUBSYSTEM 链接选项——CMake 会追加
    # 自己的 /subsystem:console，两者并存时后者生效。
    set_target_properties(music PROPERTIES
        WIN32_EXECUTABLE "$<CONFIG:Release>")
    target_link_options(music PRIVATE
        "$<$<CONFIG:Release>:/ENTRY:wmainCRTStartup>")

    # 曲库加载（几十 MB JSON 解析 + 10 万首排序）是纯 CPU 的数据搬运，Debug
    # 的 /Od 会让它慢一个量级（10 万首 17s vs Release 1s），开发时每次启动都
    # 要等。单独给这个翻译单元开优化，并关掉与 /O2 冲突的 /RTC1。
    set_source_files_properties("src/library/LibraryService.cpp"
        PROPERTIES COMPILE_OPTIONS
        "$<$<CONFIG:Debug>:/O2>;$<$<CONFIG:Debug>:/RTC->")
endif()

if(MUSIC_BUILD_TESTS)
    enable_testing()
endif()

# ---- 安装与 Windows x64 便携 ZIP（CPack）----
# 发布策略：默认 MIDI 后端是自研算法合成，零运行时依赖，因此发布包只含
# music.exe + 文档 + 许可证，不随包携带 midi-runtime（FluidSynth DLL、
# libsndfile、default.sf3）。音色库后端仍保留为可选：用户在设置页显式选择
# 且自备运行时即可用；不选择时不会加载任何 MIDI DLL。此举同时绕开 SF3 的
# LGPL/MIT 合规与冷启动/seek 延迟门槛，MIDI 不再因音色库阻塞发行。
install(TARGETS music RUNTIME DESTINATION .)
install(FILES README.md LICENSE.txt DESTINATION . OPTIONAL)
if(EXISTS "${MUSIC_SOURCE_DIR}/dist/LICENSES")
    install(DIRECTORY "${MUSIC_SOURCE_DIR}/dist/LICENSES" DESTINATION .)
endif()
# 故意不 install midi-runtime/：见上方策略说明。
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
    set(CPACK_PACKAGE_NAME "music")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_FILE_NAME "music-${PROJECT_VERSION}-win-x64")
    set(CPACK_VERBATIM_VARIABLES YES)
    include(CPack)
endif()
