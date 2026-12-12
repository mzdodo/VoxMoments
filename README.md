# VoxMoments

逐词人声效果处理宿主。导入一条干声，本地 ASR 逐词识别并给出词级时间轴，选中任意词或时段挂载
本机 VST3 效果插件，整轨离线导出 WAV。内置响度统一功能，可把录音内部忽大忽小的段落逐窗拉平到
目标 LUFS。程序同时内置 MCP 服务器，AI 助手如 WorkBuddy、豆包可以连接后直接导入整篇正确台词、
自动修正识别有误的词。

JUCE 9 / C++20 / Windows 10、11 x64。核心特性：

- 词级时间轴：CrispASR 本地识别，词与词的边界可单独选中
- 逐词挂效果：选区即插槽，VST3 采样级精度的进出场
- 响度统一：ITU-R BS.1770-4 短时响度逐窗拉平，波形同步刷新，导出成品生效
- AI 助手接口：内置 MCP 服务器，32 个工具覆盖全部功能，长任务状态可轮询

## 构建

需要 Visual Studio 2022 含 C++ 桌面开发负载、CMake 3.22+，以及 JUCE 9 源码。
JUCE 从 https://github.com/juce-framework/JUCE 获取，JUCE 本身按 AGPLv3 或商业许可双授权，
本项目选择 AGPLv3 分发，构建时把 JUCE 源码目录传入即可：

```bash
cmake -B build -DJUCE_PATH=<JUCE 源码目录>
cmake --build build --config Release --target VoxMoments
```

只做 CPU 识别的版本用独立构建目录：

```bash
cmake -B build_cpu -DVM_CPU_ONLY=ON -DJUCE_PATH=<JUCE 源码目录>
cmake --build build_cpu --config Release --target VoxMoments
```

## 运行时依赖

识别不在本仓库内，由独立项目 CrispASR 提供。构建出的 EXE 按以下顺序查找：

1. 环境变量 `CRISPASR_HOME` 指定的目录
2. EXE 同级的 `CrispASR` 目录，内有引擎与 models 子目录
3. 便携布局：脚本所在目录的上一级中的 `CrispASR`
4. 若均未找到，脚本会提示设置 `CRISPASR_HOME` 环境变量

需要的模型：qwen3-asr-1.7b 对应的 gguf、qwen3-forced-aligner-0.6b、firered-vad，
CPU 档另需 sensevoice-small。各模型的许可以其上游发布页为准。
CPU 档识别需要 Python 3 运行脚本，脚本仅用标准库；GPU 档需 NVIDIA 显卡与较新驱动。

## 自检

```bash
python -I scripts/test/selftests.py        # 全量回归
python -I scripts/test/mcp_probe.py        # MCP 服务器端到端探针
```

## 许可

本项目以 GNU AGPLv3 分发，见 [LICENSE](LICENSE)。原因：本项目静态链接 JUCE，而 JUCE 以
AGPLv3 或商业许可双授权，本项目选择 AGPLv3 路径，因此整个项目必须以兼容许可分发。
第三方组件：CrispASR 引擎及其依赖按 MIT 许可；VST3 宿主能力来自 JUCE；界面字体为思源黑体，
按 Apache License 2.0 提供。各组件的完整许可文本随其官方发布页提供。

效果插件本身不在本项目分发范围内，使用时需自行安装 VST3 插件并遵守其许可。
