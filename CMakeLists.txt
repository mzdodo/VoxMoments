cmake_minimum_required(VERSION 3.22)
project(VoxMoments VERSION 0.1.0)

# 静态链接 MSVC CRT（/MT）：EXE 不再动态依赖 MSVCP140/VCRUNTIME140(_1)，
# 便携包 EXE 根目录无需再放 VC++ 运行库 DLL，干净机器免装 Redist 直接跑。
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# CPU-only 版：cmake -DVM_CPU_ONLY=ON → 识别固定走 CPU（无 GPU 档位、无右键切换菜单）
option(VM_CPU_ONLY "Build CPU-only edition (no GPU tier / mode menu)" OFF)
# 自检开关：开启时编入 --test-* 回归测试代码；正式精简版可传 -DVM_ENABLE_SELFTESTS=OFF
option(VM_ENABLE_SELFTESTS "Build embedded --test-* self-test harnesses" ON)

# JUCE 源码位置（官方发行包解压目录），必须通过 -DJUCE_PATH=... 指定
set(JUCE_PATH "" CACHE PATH "Path to JUCE source")
if (JUCE_PATH STREQUAL "")
    message(FATAL_ERROR "未指定 JUCE 源码目录，请通过 -DJUCE_PATH=... 指定")
elseif (NOT EXISTS "${JUCE_PATH}/CMakeLists.txt")
    message(FATAL_ERROR "找不到 JUCE 源码目录: ${JUCE_PATH}")
endif()
add_subdirectory(${JUCE_PATH} "${CMAKE_BINARY_DIR}/JUCE" EXCLUDE_FROM_ALL)

juce_add_gui_app(VoxMoments
    PRODUCT_NAME "VoxMoments"
    COMPANY_NAME "VoxMoments"
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/resources/app_icon.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/resources/app_icon.png")

juce_generate_juce_header(VoxMoments)

target_sources(VoxMoments PRIVATE
    Source/Main.cpp
    Source/UiFonts.h
    Source/MainComponent.h
    Source/MainComponent.cpp
    Source/MainComponent_Audio.cpp
    Source/MainComponent_Plugins.cpp
    Source/MainComponent_Mcp.cpp
    Source/McpServer.cpp
    Source/McpServer.h)

if (VM_ENABLE_SELFTESTS)
    target_sources(VoxMoments PRIVATE Source/MainComponent_SelfTests.cpp)
endif()

# 源码含中文，强制 MSVC 以 UTF-8 解析，并开启 /MP 多文件并行编译
if (MSVC)
    target_compile_options(VoxMoments PRIVATE /utf-8 /MP)
endif()

target_compile_definitions(VoxMoments PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_VST=0
    JUCE_PLUGINHOST_LV2=0
    JUCE_WASAPI=1
    JUCE_DIRECTSOUND=1
    JUCE_ASIO=1
    JUCE_DISABLE_CAUTIOUS_PARAMETER_ID_CHECKING=1)

if (VM_CPU_ONLY)
    target_compile_definitions(VoxMoments PRIVATE VM_CPU_ONLY=1)
endif()

if (VM_ENABLE_SELFTESTS)
    target_compile_definitions(VoxMoments PRIVATE VM_ENABLE_SELFTESTS=1)
else()
    target_compile_definitions(VoxMoments PRIVATE VM_ENABLE_SELFTESTS=0)
endif()

target_link_libraries(VoxMoments PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags)

if (WIN32)
    target_link_libraries(VoxMoments PRIVATE dwmapi)
endif()

# 把 Python 识别脚本与商用开源字体/图标复制到 EXE 同级子目录
add_custom_command(TARGET VoxMoments POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:VoxMoments>/scripts"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/asr_transcript.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/crispasr_common.py"
            "$<TARGET_FILE_DIR:VoxMoments>/scripts/"
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:VoxMoments>/resources"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/app_icon.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/SourceHanSansCN-Normal.ttf"
            "$<TARGET_FILE_DIR:VoxMoments>/resources/")
