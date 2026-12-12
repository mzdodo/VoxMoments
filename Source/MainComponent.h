#pragma once

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "UiFonts.h"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 钛金石墨（Graphite Amber Pro）统一外观：硬件级立体渐变按钮、精致推子、圆角输入框与细滚条
class GlowButtonLookAndFeel : public juce::LookAndFeel_V4
{
public:
    // 「识别」按钮底部留给档位字样（GPU / CPU）的一条高度：主文字只画在上面那部分，两者不叠字。
    static constexpr int asrTierBand = 17;

    void applyMenuColours();

    juce::Font getTextButtonFont (juce::TextButton&, int) override { return vmUiFont (13.5f); }
    juce::Font getLabelFont (juce::Label&) override                { return vmUiFont (13.0f); }
    juce::Font getPopupMenuFont() override                         { return vmUiFont (13.0f); }
    juce::Font getComboBoxFont (juce::ComboBox&) override          { return vmUiFont (13.0f); }

    void drawButtonBackground (juce::Graphics& g, juce::Button& button,
                               const juce::Colour& backgroundColour,
                               bool highlighted, bool down) override
    {
        auto r = button.getLocalBounds().toFloat().reduced (0.5f);
        const float rad = juce::jmin (7.0f, r.getHeight() * 0.32f);
        const bool warm = backgroundColour.getRed() > backgroundColour.getBlue() + 50;
        const bool accentOutline = (bool) button.getProperties().getWithDefault ("vmAccentOutline", false);
        const bool slotActive    = (bool) button.getProperties().getWithDefault ("vmSlotActive", false);
        const bool slotBypassed  = (bool) button.getProperties().getWithDefault ("vmSlotBypassed", false);

        if (warm)
        {
            const auto topCol = down ? Theme::amberDim : (highlighted ? Theme::amberBright : Theme::amber.brighter (0.08f));
            const auto botCol = down ? Theme::amberDim.darker (0.1f) : Theme::amber;
            g.setGradientFill (juce::ColourGradient (topCol, r.getX(), r.getY(),
                                                     botCol, r.getX(), r.getBottom(), false));
            g.fillRoundedRectangle (r, rad);
            g.setColour (juce::Colours::white.withAlpha (down ? 0.08f : 0.24f));
            g.drawHorizontalLine ((int) std::round (r.getY() + 1.0f), r.getX() + rad, r.getRight() - rad);
        }
        else if (accentOutline)
        {
            const auto fill = Theme::amber.withAlpha (down ? 0.28f : (highlighted ? 0.22f : 0.13f));
            g.setColour (fill);
            g.fillRoundedRectangle (r, rad);
        }
        else
        {
            const auto baseTop = backgroundColour.brighter (down ? 0.0f : (highlighted ? 0.12f : 0.05f));
            const auto baseBot = down ? backgroundColour.darker (0.08f) : backgroundColour;
            g.setGradientFill (juce::ColourGradient (baseTop, r.getX(), r.getY(),
                                                     baseBot, r.getX(), r.getBottom(), false));
            g.fillRoundedRectangle (r, rad);

            // 硬件微高光：顶部 1px 柔和内反光
            g.setColour (juce::Colours::white.withAlpha (highlighted ? 0.08f : 0.045f));
            g.drawHorizontalLine ((int) std::round (r.getY() + 1.0f), r.getX() + rad, r.getRight() - rad);

            if (highlighted || down)
            {
                const float cx = r.getCentreX();
                const float top = r.getY();
                const float h = r.getHeight();
                juce::ColourGradient grad (Theme::hoverGlow.withAlpha (down ? 0.34f : 0.22f),
                                           cx, top + 1.0f,
                                           Theme::hoverGlow.withAlpha (0.0f),
                                           cx, top + h * 1.15f, true);
                g.setGradientFill (grad);
                g.fillRoundedRectangle (r, rad);
            }
        }

        // 已加载插件槽：左侧绘制 3px 精致状态指示条（启用=冰青碧，禁用=暗灰）
        if (slotActive)
        {
            const float indH = juce::jmax (10.0f, r.getHeight() - 12.0f);
            const juce::Rectangle<float> ind (r.getX() + 5.0f, r.getCentreY() - indH * 0.5f, 3.0f, indH);
            g.setColour (slotBypassed ? Theme::textMuted : Theme::teal);
            g.fillRoundedRectangle (ind, 1.5f);
        }

        const juce::Colour border = accentOutline
                                  ? Theme::amber.withAlpha (highlighted ? 0.95f : 0.62f)
                                  : (highlighted
                                         ? (warm ? Theme::amberBright : Theme::hoverGlow.withAlpha (0.78f))
                                         : (warm ? Theme::amberDim
                                                 : (slotActive ? Theme::strongBorder.brighter (0.14f)
                                                               : Theme::strongBorder)));
        g.setColour (border);
        g.drawRoundedRectangle (r, rad, 1.0f);
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& button,
                         bool highlighted, bool down) override
    {
        const auto bg = button.findColour (juce::TextButton::buttonColourId);
        const bool warm = bg.getRed() > bg.getBlue() + 50;
        const bool lit = highlighted || down;
        const auto fg = warm ? button.findColour (juce::TextButton::textColourOffId)
                             : (lit ? Theme::textPrimary
                                    : button.findColour (juce::TextButton::textColourOffId));
        g.setColour (fg);

        const auto txt = button.getButtonText();
        auto area = button.getLocalBounds();

        // 播放 / 暂停用清晰矢量图标绘制，不依赖系统符号字体字形（思源黑体不含 U+23F8）
        if (txt == juce::String::fromUTF8 ("▶"))
        {
            const auto c = area.toFloat().getCentre();
            const float r = juce::jmin (area.getWidth(), area.getHeight()) * 0.25f;
            juce::Path tri;
            tri.addTriangle (c.x - r * 0.62f, c.y - r,
                             c.x - r * 0.62f, c.y + r,
                             c.x + r * 0.98f, c.y);
            g.fillPath (tri);
            return;
        }
        if (txt == juce::String::fromUTF8 ("⏸"))
        {
            const auto c = area.toFloat().getCentre();
            const float h = juce::jmin (area.getWidth(), area.getHeight()) * 0.44f;
            const float w = juce::jmax (2.5f, h * 0.26f);
            const float gap = w * 1.25f;
            g.fillRoundedRectangle (c.x - gap * 0.5f - w, c.y - h * 0.5f, w, h, 1.2f);
            g.fillRoundedRectangle (c.x + gap * 0.5f,     c.y - h * 0.5f, w, h, 1.2f);
            return;
        }

        auto font = getTextButtonFont (button, button.getHeight());
        if (warm || highlighted || down) font = font.boldened();
        // 「识别」按钮不再有底部档位徽章：两版固定档位，整块按钮只显示「识别」并居中。

        g.setFont (font);
        g.drawText (txt, area, juce::Justification::centred, true);
    }

    void drawLinearSlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float /*minSliderPos*/, float /*maxSliderPos*/,
                           juce::Slider::SliderStyle style, juce::Slider& slider) override
    {
        if (style != juce::Slider::LinearHorizontal)
        {
            juce::LookAndFeel_V4::drawLinearSlider (g, x, y, width, height, sliderPos, 0.0f, 0.0f, style, slider);
            return;
        }

        const float trackH = 5.0f;
        const float cy = (float) y + (float) height * 0.5f;
        const juce::Rectangle<float> track ((float) x, cy - trackH * 0.5f, (float) width, trackH);

        // 凹槽轨道
        g.setColour (Theme::canvas);
        g.fillRoundedRectangle (track, trackH * 0.5f);
        g.setColour (Theme::hairline);
        g.drawRoundedRectangle (track, trackH * 0.5f, 1.0f);

        // 零点刻度（电平 0.0 dB / 声像居中 0.0）
        const double minV = slider.getMinimum();
        const double maxV = slider.getMaximum();
        float zeroX = (float) x;
        if (minV < 0.0 && maxV > 0.0)
        {
            const double norm0 = (0.0 - minV) / (maxV - minV);
            zeroX = (float) x + (float) (norm0 * (double) width);
            g.setColour (Theme::strongBorder);
            g.drawVerticalLine ((int) std::round (zeroX), cy - 6.0f, cy + 6.0f);
        }

        // 亮色有效段：双极推子（含 0 点）从 0 点向滑块延伸，清晰表达增/减或左/右偏
        const float fillL = juce::jmin (zeroX, sliderPos);
        const float fillR = juce::jmax (zeroX, sliderPos);
        if (fillR - fillL > 1.0f)
        {
            g.setColour (Theme::amber);
            g.fillRoundedRectangle (fillL, track.getY(), fillR - fillL, trackH, trackH * 0.5f);
        }

        // 精致圆滑块（带外阴影描边与中心高光点）
        const bool active = slider.isMouseOverOrDragging();
        const float thumbR = active ? 7.2f : 6.2f;
        const juce::Rectangle<float> thumb (sliderPos - thumbR, cy - thumbR, thumbR * 2.0f, thumbR * 2.0f);
        g.setColour (Theme::canvas.withAlpha (0.85f));
        g.fillEllipse (thumb.expanded (1.4f));
        g.setColour (active ? Theme::amberBright : Theme::amber);
        g.fillEllipse (thumb);
        g.setColour (Theme::amberText.withAlpha (0.55f));
        g.fillEllipse (sliderPos - 1.8f, cy - 1.8f, 3.6f, 3.6f);
    }

    void fillTextEditorBackground (juce::Graphics& g, int width, int height, juce::TextEditor& te) override
    {
        const auto r = juce::Rectangle<float> (0.0f, 0.0f, (float) width, (float) height).reduced (0.5f);
        const float rad = juce::jmin (11.0f, r.getHeight() * 0.45f);
        g.setColour (te.findColour (juce::TextEditor::backgroundColourId));
        g.fillRoundedRectangle (r, rad);
    }

    void drawTextEditorOutline (juce::Graphics& g, int width, int height, juce::TextEditor& te) override
    {
        const auto r = juce::Rectangle<float> (0.0f, 0.0f, (float) width, (float) height).reduced (0.5f);
        const float rad = juce::jmin (11.0f, r.getHeight() * 0.45f);
        const bool focused = te.hasKeyboardFocus (true) && ! te.isReadOnly();
        g.setColour (focused ? Theme::amber.withAlpha (0.85f)
                             : te.findColour (juce::TextEditor::outlineColourId));
        g.drawRoundedRectangle (r, rad, focused ? 1.3f : 1.0f);
    }

    void drawScrollbar (juce::Graphics& g, juce::ScrollBar&, int x, int y, int width, int height,
                        bool isScrollbarVertical, int thumbStartPosition, int thumbSize,
                        bool isMouseOver, bool isMouseDown) override
    {
        if (thumbSize <= 0) return;
        juce::Rectangle<float> thumb;
        if (isScrollbarVertical)
            thumb = { (float) x + 2.0f, (float) thumbStartPosition + 1.0f,
                      (float) width - 4.0f, (float) thumbSize - 2.0f };
        else
            thumb = { (float) thumbStartPosition + 1.0f, (float) y + 2.0f,
                      (float) thumbSize - 2.0f, (float) height - 4.0f };
        g.setColour ((isMouseOver || isMouseDown) ? Theme::amber.withAlpha (0.65f)
                                                  : Theme::strongBorder.withAlpha (0.75f));
        g.fillRoundedRectangle (thumb, juce::jmin (thumb.getWidth(), thumb.getHeight()) * 0.5f);
    }

    std::unique_ptr<juce::AlertWindow> createAlertWindowForOptions (const juce::MessageBoxOptions&) override;
};

class McpServer;   // 内嵌 MCP 服务器（Source/McpServer.h，仅 .cpp 需要完整类型）

class MainComponent : public juce::Component,
                      public juce::FileDragAndDropTarget,
                      public juce::Timer,
                      public juce::ChangeListener
{
public:
    MainComponent();
    ~MainComponent() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    bool isInterestedInFileDrag (const juce::StringArray& files) override;
    void filesDropped (const juce::StringArray& files, int x, int y) override;

    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;   // 悬停循环色条时换手势光标
    void mouseExit (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;

    void timerCallback() override;
    void changeListenerCallback (juce::ChangeBroadcaster* source) override;

    // 菜单 / 按钮动作
    void importAudio();
    void runASR();
    void runASRWith (bool cpu, const juce::String& context);
    void asrMenu();                       // 「识别」按钮右键：GPU / CPU 档位

    // 「识别」的硬件档位判定：GPU 档要吃多少显存、本机实际有什么
    static constexpr juce::int64 kAsrGib      = 1024LL * 1024 * 1024;
    static constexpr juce::int64 kAsrNeedVram = 6 * kAsrGib;
    struct AsrHardware
    {
        bool hasNvidia = false;
        juce::int64 vramBytes = 0;   // 独显显存；没独显时是最大适配器的显存（一般是集显）
        juce::int64 ramBytes  = 0;   // 物理内存总量
        juce::String adapter;        // 适配器名字，够写进对话框
    };
    static AsrHardware  probeAsrHardware();
    static bool         gpuMeetsAsrRequirements (const AsrHardware& hw);
    static juce::String asrHardwareText (const AsrHardware& hw);
    void updateAsrModeLabel();            // 刷新按钮旁的 GPU/CPU 档位显示
    void pluginMenu();                    // 「插件」按钮：原菜单栏「插件」菜单
    // ---- 声卡：音频输出设备选择（含 ASIO 驱动） ----
    void initAudioDevices();              // 启动时先按上次保存的设备设置打开，失败回默认
    void openDeviceSettings();            // 「声卡」按钮：弹出 AudioDeviceSelectorComponent 窗口
    void saveDeviceSettings();            // createStateXml 落盘到 %APPDATA%\VoxMoments\AudioDevice.xml
    void exportAudio();
    void exportMenu();                    // 「导出」按钮右键：导出 Cubase 导航轨
    void exportCubaseNav();               // 弹窗填 BPM 后导出 Cubase .dawproject MIDI 导航轨
    int  writeCubaseDawproject (const juce::File& outFile, double bpm, juce::String& error) const;
    // ---- 工程文件 .vmp：识别文本 + 词表 + 插件工作状态（音频另存到同一目录） ----
    void saveProject (bool saveAs);
    void saveMenu ();                        // 「保存」按钮右键：菜单只一项「另存为…」          // 「保存」左键存到音频同目录；右键「另存为」自选位置
    void openProject ();                     // 「打开」：音频 + 词表 + 插件链与参数一次读回，不用再识别
    bool writeProjectFile (const juce::File& vmp, juce::String& error);
    bool loadProjectFile (const juce::File& vmp, bool interactive = true);
    juce::File defaultProjectFile() const;   // 音频同目录、同名的 .vmp
    void loadPluginForSlot (int slotIndex);

    // VST3 扫描（后台线程；首次启动无缓存时自动触发）
    void scanPlugins (bool fullRescan);     // false = 增量，true = 清空后全部重扫
    void addScanFolder();
    void resetScanPaths();
    void showScanPaths();
    bool isScanningPlugins() const { return pluginsScanning.load(); }

    void applyMoment();
    void removeMoment();
    void showAbout();

    // ---- MCP（Agent 控制）----
    // tools/call 处理器体：由 McpServer::executor 保证在消息线程执行。
    // 返回给 Agent 的文本；isError=true 表示工具级错误（MCP 语义 isError:true）。
    juce::String mcpToolCall (const juce::String& tool, const juce::var& args, bool& isError);
    // 完整状态快照（get_state 的数据源；只在消息线程调用）
    juce::var mcpGetStateJson();

private:
    // ASR 词级结果，start/end 单位为秒
    struct Word
    {
        juce::String text;
        double start = 0.0;
        double end   = 0.0;
    };

    // 试听源：读取已载入缓冲区的一段 → 重取样到设备采样率 → 串行过当前选区的插件链
    class SelectedRangeSource : public juce::AudioSource
    {
    public:
        SelectedRangeSource (const juce::AudioBuffer<float>& b, int start, int len,
                             double sourceSampleRate,
                             std::vector<juce::AudioProcessor*> chainIn,
                             int pluginBlockSize,
                             float gainDbIn = 0.0f, float panIn = 0.0f);
        void prepareToPlay (int samplesPerBlockExpected, double outputSampleRate) override;
        void releaseResources() override {}
        void getNextAudioBlock (const juce::AudioSourceChannelInfo&) override;
        void setLooping (bool enabled) { looping = enabled; }
        void setInitialPosition (double relPos) { position.store (juce::jmax (0.0, relPos)); }
        // 循环陷阱：普通播放（loop=false）的源位置一旦跨过 trapEnd（源内相对样本），
        // 就跳回 trapStart 继续读——紫色循环段武装着时，从外面播进来就驻留在循环里。
        // 必须在起播前设置（音频线程只读，播放期间不改）；trapEnd <= trapStart 表示无陷阱。
        void setLoopTrap (int relStart, int relEnd) { trapStart.store (relStart); trapEnd.store (relEnd); }
        // 自检用：音频线程真的拉了几个块 / 回绕了几次。光看 playing 标志只能证明
        // 「界面以为在播」，证明不了声卡真的在取数据。
        long long getBlocksPulled() const { return blocksPulled.load(); }
        int       getLoopWraps()    const { return loopWraps.load(); }
        double getCurrentSec() const;

        // 整段播放用：每个已应用 Moment 一段「时间区间 + 自己的插件链 + 电平声像」。
        // 播放头进入区间才套用，区间之间走干声——这样整段播放与离线导出的听感一致。
        struct MomentLayer
        {
            int startSample = 0;     // 源缓冲内的绝对起点（含，= 核心段往前扩前导）
            int endSample   = 0;     // 绝对终点（不含，= 核心段往后扩尾巴）
            // 核心段 [coreStartSample, coreEndSample)：该 Moment 语音的真实首尾样本。
            //  - 前导 [startSample, coreStartSample)：真音频只喂给插件链进入状态，
            //    输出保持干声（与导出一致：写回从核心起点开始，不向后多染 50ms）；
            //  - 核心：链的输出整体替换（含电平/声像）；
            //  - 尾巴 [coreEndSample, endSample)：插件链改喂**静音**，剩下的只是这一段
            //    自己的混响/延迟余响，叠加回干声——后续未选中的台词不再被这条链处理。
            // 无前后余量的层（自检）令 coreStart=start、coreEnd=end 即可。
            int coreStartSample = 0;
            int coreEndSample   = 0;
            std::vector<juce::AudioProcessor*> instances;  // 由 ownedInstances 持有
            float gainDb = 0.0f;
            float pan    = 0.0f;
            bool  hasGainPan = false;
        };
        void setMomentLayers (std::vector<MomentLayer> layers,
                              std::vector<std::unique_ptr<juce::AudioPluginInstance>> ownedIn);

        // 摘走整段播放持有的插件实例（调用前必须已 removeAudioCallback）。
        // 摘走后交回 MainComponent::retireInstances 放进退休池复用：iZotope 这类插件
        // 最怕「销毁再重建」，整段播放每轮 new/delete 等于自己踩 iZRelay 崩溃。
        std::vector<std::unique_ptr<juce::AudioPluginInstance>> takeOwnedInstances()
        {
            auto out = std::move (ownedInstances);
            for (auto& layer : momentLayers)
                layer.instances.clear();
            return out;
        }

        // 电平 / 声像：插件链之后套用；播放中可通过推子实时调整（仅单段试听）
        void setGainPan (float db, float p)
        {
            if (! timelineMode) { gainDbAtomic.store (db); panAtomic.store (p); }
        }
        std::function<void()> onFinished;
    private:
        // onFinished 只允许触发一次：position 越过末尾之后每个音频块都会命中那条判断，
        // 不加闩就会每块往消息队列投一条 callAsync（停止播放前能堆出几百条）。
        std::atomic<bool> finishedFired { false };
        std::atomic<bool> looping { false };
        std::atomic<int>  trapStart { -1 };    // 循环陷阱（源内相对样本）；end<=start = 不设
        std::atomic<int>  trapEnd   { -1 };
        std::atomic<long long> blocksPulled { 0 };
        std::atomic<int> loopWraps { 0 };
        const juce::AudioBuffer<float>& buffer;
        int startSample, length;
        double sampleRate;                  // 源文件采样率
        double outputRate  = 0.0;           // 声卡采样率
        std::atomic<double> position { 0.0 };// 源内已读位置（可取小数，用于重取样）
        std::vector<juce::AudioProcessor*> chain;
        int pluginBlockSize = 512;          // 插件链 prepareToPlay 时用的块长
        int hostBlockSize   = 512;          // 声卡实际块长
        juce::MidiBuffer midi;
        std::atomic<float> gainDbAtomic { 0.0f }; // 该 Moment 的电平（dB）
        std::atomic<float> panAtomic { 0.0f };    // 该 Moment 的声像（-1=L … +1=R）

        bool timelineMode = false;                              // true = 整段播放（按区间套效果）
        std::vector<MomentLayer> momentLayers;                  // 按 startSample 升序
        std::vector<std::unique_ptr<juce::AudioPluginInstance>> ownedInstances;
        // 前导/尾巴用的过渡缓冲（仅音频线程）：在 prepareToPlay 中预分配，避免音频线程堆分配；
        // procScratch 用于单声道输出或带侧链/辅助总线插件时凑齐通道数，防止 processBlock 越界。
        juce::AudioBuffer<float> regionScratch;
        juce::AudioBuffer<float> procScratch;
        int maxPluginChannels = 2;
        void processChainSafe (const std::vector<juce::AudioProcessor*>& procs,
                               juce::AudioBuffer<float>& ioBuf, int numSamples);
    };

    // 由连续词组成的乐句
    struct Phrase
    {
        int first = 0;
        int last  = 0;
    };

    // 单个效果槽：一个 VST3 实例 + 参数状态 + 该插件自己的窗口
    struct Slot
    {
        juce::String name;
        juce::String identifier;
        juce::MemoryBlock state;
        // 临时禁用：实例与参数都原样留着，但不进试听链路。「应用」时插件与参数照样
        // 写进记录，只是多带一个 bypassed 标记（渲染跳过）——Bypass 不是删除，
        // 切走再回来还得把它原样读回机架，仍然是关着的。
        bool bypassed = false;
        std::unique_ptr<juce::AudioPluginInstance> instance;
        juce::AudioProcessorEditor* editor = nullptr;  // 生命周期归 instance 所有
        std::unique_ptr<juce::DocumentWindow> window;  // 声明在 instance 之后：先销毁窗口再释放实例
    };

    // 已应用的效果链快照：只存参数状态（不含实例），可自由复制、供离线渲染
    struct SlotSnapshot
    {
        juce::String name;
        juce::String identifier;
        juce::MemoryBlock state;
        // 记这条快照时该槽是否被临时禁用：插件与参数照存，只是渲染时跳过。
        // Bypass 不是删除——回到这段要能把插件连同参数读回机架，仍是关着的状态。
        bool bypassed = false;
    };

    struct BakedMoment
    {
        int firstWord = 0;
        int lastWord  = 0;
        double start  = 0.0;
        double end    = 0.0;
        std::array<SlotSnapshot, 6> slots;
        bool applied = true;
        float gainDb = 0.0f;   // Moment 级电平（dB）与声像（-1=L … +1=R）
        float pan    = 0.0f;
    };

    // 一个 Moment = 当前选区的 6 个效果槽 + 电平声像
    struct Moment
    {
        std::array<Slot, 6> slots;
        bool applied = false;
        float gainDb = 0.0f;   // Moment 级电平（dB）与声像（-1=L … +1=R）
        float pan    = 0.0f;
    };

    // 台词连续排版：所有词按面板宽度自然流动换行，句首只留一个细小的时间标记，
    // 不再一句一张卡片（一屏能看到整段台词，长句也不会被切掉）
    class TranscriptPane : public juce::Component
    {
    public:
        explicit TranscriptPane (MainComponent& ownerIn);
        int  layoutAtWidth (int width);       // 重新排版，返回所需高度
        void ensureWordVisible (int wordIndex);
        void paint (juce::Graphics&) override;
        void mouseDown (const juce::MouseEvent&) override;
        void mouseDrag (const juce::MouseEvent&) override;
        void mouseUp (const juce::MouseEvent&) override;
        void mouseMove (const juce::MouseEvent&) override;
        void mouseExit (const juce::MouseEvent&) override;
        void mouseDoubleClick (const juce::MouseEvent&) override;

        // 自检用：某词块在面板内的中心点（找不到返回 {-1,-1}）。
        juce::Point<int> wordCentreForTest (int wordIndex) const;
    private:
        struct Item
        {
            juce::Rectangle<int> r;
            int word = -1;                    // 词下标；-1 表示标点占位
            int line = 0;                     // 所在行号（用于整段高亮的连片绘制）
            juce::String label;               // word<0 时显示的标点
        };

        int  hitTest (juce::Point<int> p) const;
        int  hitNearest (juce::Point<int> p) const;   // 拖动用：取最近的行 + 最近的词，经过空白也不中断

        MainComponent& owner;
        std::vector<Item> items;      // 仅词
        std::vector<Item> punctItems; // 千问原文标点（跟随词后摆放）
        int hoveredWord = -1;
        int anchorWord  = -1;         // 按下时的锚点词：拖动按锚点算区间，可以往回缩
        int lastDragWord = -1;        // 上一次已处理的拖动词，避免同一点重复计算
        int dblClickSelFirst = -1;    // 第一次按下前的多选区：供 mouseDoubleClick 还原整段编辑
        int dblClickSelLast  = -1;
        // 本次拖动是否已经跨过了生成选区需要的 5px 阈值。没跨阈值的位移只是
        // 「按住不动」；跨过之后哪怕命中的还是按下那个词，也要真的生成 1 词选区——
        // 此前直接用 `idx == lastDragWord` 判断，而它在 mouseDown 里就被初始化成
        // 锚点词，导致同词内拖动被跳过、最少要拖到第二个词才出选区。
        bool dragPastThreshold = false;
    };

    // 词表排版重算（宽度变化 / 词表更新后调用）
    void refreshTranscript();

    // 扫描线程与界面之间的共享状态
    struct ScanState
    {
        std::atomic<bool>   cancelRequested { false };
        std::atomic<bool>   abandoned { false };
        std::atomic<bool>   finished { false };
        std::atomic<double> progress { 0.0 };
        std::mutex lock;
        std::mutex ioLock;
        std::string currentFile;
    };

    // 后台识别脚本与进度遮罩之间的共享状态（线程只碰原子量/锁保护字段，不碰 UI 组件）
    struct AsrState
    {
        std::atomic<bool>   cancelRequested { false };
        std::atomic<bool>   finished { false };
        std::atomic<double> progress { -1.0 };
        juce::int64 startedMs = 0;
        juce::int64 lastReadSize = -1;
        juce::File progressFile;
        std::mutex lock;
        std::string detail;
        std::string error;
        std::vector<std::pair<double, double>> samples;
    };

    // 扫描进度遮罩：覆盖主界面，30Hz 轮询共享状态；取消 4 秒后线程仍未返回则触发 onAbort
    class ScanOverlay : public juce::Component, private juce::Timer
    {
    public:
        ScanOverlay (std::shared_ptr<ScanState> stateIn, bool fullRescan,
                     std::function<void()> onCancelIn, std::function<void()> onAbortIn);
        void paint (juce::Graphics&) override;
        void resized() override;
    private:
        void timerCallback() override;
        std::shared_ptr<ScanState> state;
        std::function<void()> onCancel, onAbort;
        juce::Label titleLabel, fileLabel, percentLabel;
        juce::TextButton cancelButton;
        juce::Rectangle<float> barArea;
        juce::String lastFile;
        bool cancelAsked = false;
        double abortAt = 0.0;
    };

    // 后台任务（识别 / 对齐）进度遮罩：点下「识别」立刻出现，盖住整个主界面。
    // 进度由脚本经 stdout 的 VM_PROGRESS 行推来（见 crispasr_common.py）；
    // 还没收到任何进度（progress < 0，例如模型还在加载）时画来回滑动的亮条，表示"在忙"而不是卡死。
    class TaskOverlay : public juce::Component, private juce::Timer
    {
    public:
        TaskOverlay (const juce::String& titleIn, std::shared_ptr<AsrState> stateIn,
                     std::function<void ()> onCancelIn);
        void paint (juce::Graphics&) override;
        void resized() override;
    private:
        void timerCallback() override;
        std::shared_ptr<AsrState> state;
        std::function<void ()> onCancel;
        juce::Label titleLabel, detailLabel, percentLabel;
        juce::TextButton cancelButton;
        juce::Rectangle<float> barArea;
        juce::String lastDetail;
        double lastPaintedProgress = -2.0;
        int animTick = 0;
        bool cancelAsked = false;
    };

    // 插件选择对话框（仿 DAW 插件浏览器）：左侧按「功能分类 / 厂商」分页浏览，
    // 右侧列表 + 搜索；双击 / Enter 加载，Esc 取消
    class PluginChooser : public juce::Component, private juce::ListBoxModel
    {
    public:
        class SideList;   // 左侧分类列表（自带独立的 ListBoxModel，定义在 .cpp）
        PluginChooser (juce::Array<juce::PluginDescription> typesIn, int slotIndex,
                       const juce::String& preferredIdentifier);
        ~PluginChooser() override;
        void paint (juce::Graphics&) override;
        void resized() override;
        bool keyPressed (const juce::KeyPress&) override;
        std::unique_ptr<juce::PluginDescription> getChosenType() const;
    private:
        int  getNumRows() override;
        void paintListBoxItem (int row, juce::Graphics&, int width, int height, bool selected) override;
        void listBoxItemDoubleClicked (int row, const juce::MouseEvent&) override;
        void searchQueryChanged ();   // 搜索框文本变了：由 onTextChange 直接回调，不再轮询
        void applyFilter();
        void rebuildSidebar();
        void refreshList();         // 重新过滤 + 刷新右侧列表并选中第一行
        void setTab (int index);    // 0 = 功能分类，1 = 厂商
        void accept (int row);

        struct PluginMeta
        {
            juce::StringArray funcLabels;
            juce::String searchKey;   // 预拼接小写搜索串：name + manufacturer + category
            juce::String vendor;
        };

        juce::Array<juce::PluginDescription> allTypes;
        std::vector<PluginMeta> allMeta;
        juce::Array<int> filtered;      // 列表行号 -> allTypes 下标
        int chosenIndex = -1;
        int slotIndex = 0;
        juce::String lastQuery;
        juce::String preferredIdentifier;   // 该槽上次用的插件：打开时优先选中

        int tabIndex = 0;               // 当前分页：0 功能 / 1 厂商
        int sideIndex = 0;              // 左侧选中条目，0 固定为「全部」
        juce::StringArray sideNames;    // 左侧条目名
        juce::Array<int>  sideCounts;   // 对应插件数

        juce::Label titleLabel, countLabel;
        juce::TextButton tabButtons[2];
        juce::TextEditor searchBox;
        juce::ListBox listBox;
        std::unique_ptr<SideList> sideList;
        juce::TextButton okButton, cancelButton;
    };
    Word   getWord (int index) const;
    bool   isWordApplied (int index) const;
    bool   isWordSelected (int index) const;
    juce::String getSearchText() const;
    // ---- 搜索：把命中词全部高亮，并把光标 + 播放指针放到命中处 ----
    void   applySearch (bool jumpToFirst);   // 重算命中；jumpToFirst 时定位到第一处
    void   stepSearchMatch (int dir);        // Enter：跳到下一 / 上一处命中
    bool   isWordSearchMatch (int index) const;   // 该词是否落在任一命中区间
    int    getSearchMatchCount() const { return (int) searchMatches.size(); }
    int    getSearchActiveIndex() const { return activeMatch; }
    void   selectSingleWord (int index);
    void   setCursorWord (int index);  // 点击词 = 闪烁光标（只移播放指针，不产生选区块）
    void   movePlayheadToSelection();  // 选词后：停播并把播放头放到选区起点
    void   setPlayheadAtTime (double seconds);  // 波形上点/拖播放指针，台词区光标同步到所在词
    int    wordIndexAtTime (double t) const;    // 时刻 → 词下标（不在词内取前面最近的词；无词表返回 -1）
    void   togglePlayFromPlayhead ();           // 空格 / 「▶ 播放」共用：在播就停，否则从播放头播
    void   extendWordSelection (int index);
    void   selectWordRange (int a, int b);   // 拖动中按锚点设区间（可收缩）
    void   commitWordSelection();            // 松开鼠标后：回载该段的插件与电平/声像
    void   showWordMenu (int wordIndex, juce::Point<int> screenPos);   // 右键菜单（只有「编辑」）
    void   wordEditRange (int wordIndex, int& first, int& last) const;  // 编辑范围：在多选里=整段，否则单个词
    static void fillWordMenu (juce::PopupMenu& menu, int wordCount);    // 菜单内容（自检数条目用）
    void   showWordEditBox (int wordIndex);                            // 手动改词
    void   applyWordEdit (int first, int last, const juce::String& text);  // 改词的实际执行
    void   rebuildPhrases (bool keepPunct = false);   // keepPunct：手动改词后沿用迁移过的标点
    void   playSelection();
    void   playMomentLoop (int momentIndex);
    int    momentAtLoopBar (juce::Point<int> screenPoint) const;
    void   playAll();                   // 整段播放（按已应用 Moment 的时间轴套效果）
    void   startPlaybackRange (int startSample, int lenSamples,
                               std::vector<juce::AudioProcessor*> chain,
                               float gainDb, float pan, bool loop = false);   // 单段试听的公共实现
    void   startPlaybackTimeline (int startSample, int lenSamples,
                                  const std::vector<BakedMoment>& baked,
                                  double armedStart = 0.0, double armedEnd = 0.0);  // 整段播放：逐段挂效果；armedXxx= 武装的循环段（进入即驻留）
    void   attachPlayback (std::unique_ptr<SelectedRangeSource> src, int startSample); // 接线与按钮状态
    void   stopPlayback();
    bool   keyPressed (const juce::KeyPress&) override;     // 空格 = 整段播放 / 停止
    int    getPlayingWordIndex() const;

    bool   importAudioFile (const juce::File& file);
    // 「响度」按钮：逐窗短时响度拉平到目标 LUFS；restore=true 时恢复导入时的原始采样。
    // 返回可直接给状态栏/MCP 的摘要；失败返回空串。
    juce::String normaliseLoudness (double targetLufs = -16.0, double rangeDb = 12.0, bool restore = false);
    juce::String getLoudnessSummary() const { return loudnessSummary; }
    // ---- MCP 用的非交互拆分 ----
    juce::String exportPrecheck();   // 空串 = 可以导出；否则为不可导出的原因
    void startExportThread (const juce::File& out);   // 渲染线程启动（原保存框回调里的逻辑原样搬来）
    // 按名称关键字给槽装载插件（不区分大小写子串匹配）；替换该槽原有插件
    bool loadPluginByName (int slotIndex, const juce::String& keyword, juce::String& error);
    void setStatus (const juce::String& text);
    void selectionToMoment (bool restoreFromRecord = true);
    void updateWaveSelection();
    void syncGainPanControls();   // 电平 / 声像推子与当前 Moment 双向同步
    void gainPanChanged();        // 推子被用户拖动：写回 current + 已应用记录 + 实时试听
    void resetSection();   // 「复位」：全局清选区/已应用效果 + 清 6 槽 + 电平/声像归零
    bool suppressGpCallback = false;

    // 选区切换时回载该段的插件链（保证试听与导出一致）
    void restoreChainForSelection();
    // 单击词/波形放光标（不产生选区）时，也要把光标所在已应用段的插件链与参数显示回来；
    // 点在没有记录的词上时，若机架正对应某段已应用记录则清空，避免展示上一段的插件。
    juce::String restoreAppliedChainAtCaret (int wordIndex);
    // 生成状态栏文案：这一段用了哪些插件、电平/声像多少。
    juce::String describeAppliedMoment (const BakedMoment& m) const;
    // 找与选区相交的已应用记录：精确匹配优先，否则取「点击的词落在哪一段内」。
    // 返回 -1 表示这一段没有记录。回载/读回都用它，写入（应用/粘贴）仍走精确匹配。
    int  findAppliedMomentFor (int first, int last) const;
    struct ChainLoadResult
    {
        bool changed = false;
        bool allLoaded = true;
        juce::String warning;
    };
    ChainLoadResult loadMomentChainDetailed (const BakedMoment& m);
    bool loadMomentChain (const BakedMoment& m);   // 插件相同只灌参数，不同才重建
    // 这条快照进不进渲染链：空槽与被临时禁用的槽都不进。试听 / 整段播放 / 导出同一个口径。
    static bool slotRenders (const SlotSnapshot& s)
        { return s.identifier.isNotEmpty() && ! s.bypassed; }
    void invalidateChainLink() { chainMomentFirst = chainMomentLast = -1; }
    int  chainMomentFirst = -1, chainMomentLast = -1;  // 当前机架对应哪段已应用记录

    // ---- VST3 扫描与选择 ----
    class ScanOverlay;   // 扫描进度遮罩
    class PluginChooser; // 分类浏览的插件选择对话框
    class PluginWindow;  // 插件原生界面的独立窗口（关掉不销毁实例）

    static juce::File getAppDataDir();
    static juce::File getPluginListFile();
    static juce::File getScanPathsFile();
    static juce::File getDeviceSettingsFile();
    static juce::File getDeadMansPedalFile();
    static juce::File getMcpPortFile();   // %APPDATA%\VoxMoments\mcp.txt：`port=NNNN`，缺省 8732
    juce::StringArray getScanPaths();
    void loadPluginList();
    bool savePluginList();
    void cancelScan();
    void abortScan();
    void finishScan (const std::shared_ptr<juce::KnownPluginList>& list, bool cancelled, bool fullRescan);
    void cancelScanAndWait();
    void showPluginChooser (int slotIndex);
    void pluginChosen (int slotIndex, int result);
    void openPendingChooser();
    void updateSlotButtonText (int i);
    void refreshSlotButtons();
    void toggleSlotBypass (int i);   // 左侧小开关：临时禁用 / 恢复这一槽的插件

    // 插件窗口与试听链路
    void showSlotWindow (int slotIndex);
    void closeSlotWindow (int slotIndex);   // 只隐藏窗口，实例与参数保留
    void slotMenu (int slotIndex);
    void clearSlot (int slotIndex);         // 清空槽：停播 → 拆窗口 → 删编辑器 → 放实例
    // 先关窗再拆编辑器；keepForReuse=true 时实例转入退休池而不真正 delete。
    // iZotope（iZRelay）插件反复 create/destroy 会让其内部授权对象失效并在
    // 重建/开窗时于 iZRelay.dll 内 0xC0000005，所以用户操作路径一律复用实例。
    void releaseSlot (Slot& slot, bool keepForReuse = false);
    void resetSlot (Slot& slot, bool keepForReuse = true);
    bool installPluginInSlot (int slotIndex, const juce::PluginDescription& desc,
                              bool openWindow, juce::String& error);
    std::unique_ptr<juce::AudioPluginInstance> takeRetiredInstance (const juce::String& identifier);
    std::unique_ptr<juce::AudioPluginInstance> acquirePluginInstance (
        const juce::PluginDescription& desc, double rate, int blockSize, juce::String& error);
    void retireInstance (std::unique_ptr<juce::AudioPluginInstance> inst);
    void retireInstances (std::vector<std::unique_ptr<juce::AudioPluginInstance>> list);
    bool alignDeviceToSampleRate (double wantedRate);
    double getDeviceSampleRate() const;
    int    getDeviceBlockSize() const;

    // 阶段 4：脚本调用与词表加载
    void runWordScript (const juce::File& script, const juce::File& outJson,
                        const juce::StringArray& extraArgs);
    // 进度遮罩与子进程输出解析（协议见 scripts/crispasr_common.py 顶部说明）
    void showTaskOverlay (const juce::String& title, const std::shared_ptr<AsrState>& state);
    void closeTaskOverlay();
    // 读脚本落的进度文件（VM_PROGRESS / VM_ERROR 行）→ 更新遮罩文字与百分比并采样
    static void readProgressInto (const std::shared_ptr<AsrState>& state);
    static void requestTaskCancel (const std::shared_ptr<AsrState>& state);  // 写下 .cancel 请脚本停手
    static void writeAsrProgressTrace (const std::shared_ptr<AsrState>& state, bool ok,
                                       bool cancelled, const juce::File& out);
    bool loadWordsFromJson (const juce::File& jsonFile);
    struct PreparedExportMoment
    {
        BakedMoment moment;
        std::vector<juce::AudioProcessor*> chain;   // 非拥有，由 exportOwnedInstances 持有
        int procChannels = 2;
        int totalLatency = 0;
    };
    void renderAndWrite (const juce::File& outFile,
                         const std::vector<PreparedExportMoment>& prepared,
                         const std::atomic<bool>* cancelFlag = nullptr);
#if VM_ENABLE_SELFTESTS
    void runCliSelfTestsIfRequested();
    void runTimelineCheck (const juce::File& wav, const juce::String& pluginKw = {},
                           const juce::File& outFile = {});
    void runChainRestoreSelfTest (const juce::File& out);
    void runClickRestoreSelfTest (const juce::File& out);
    void runInstanceReuseSelfTest (const juce::File& out);
    void runRemoveSelfTest (const juce::File& out);
    void runProjectSelfTest (const juce::File& out);
    void runTierClickSelfTest (const juce::File& out);
#endif
    void setBusy (bool busy);
    static juce::File getScript (const juce::String& name);
    static juce::String getPythonExe();
    void loadAsrSettings();               // 识别档位（GPU/CPU、热词）持久化
    void saveAsrSettings() const;
    void themeMenu (juce::PopupMenu& menu);   // 菜单面板是独立窗口，得显式把主界面的 L&F 递给菜单
    void confirmAsrCpuFallback (bool runAfterConfirm);    // 显存不足对话框：确认后切 CPU 档；runAfterConfirm 决定是否顺手开跑识别
    void showNoSelectionNotice();                         // 空槽点击但没选词：弹自绘提示框，行为不变（仍不加载）
    void fillAsrMenu (juce::PopupMenu& menu);             // 「识别」右键菜单两项（GPU / CPU 永远都能点）
    void chooseAsrMode (int itemId);                      // 菜单选完落地：硬件不够却选 GPU → 弹框，不直接切档

    // bodyRange = 波形主体按下后拖开 ≥5px 升级出的「拉选区」：端点时间框范围，
    // 词区间按时间反推（与拉杆同一套精确选区语义），台词区同步高亮。
    enum class DragMode { none, leftHandle, rightHandle, playhead, bodyRange, waveWord };
    DragMode dragMode = DragMode::none;
    // 波形拉杆改过时间范围后，selStart/selEnd 就是最终选区，不能被词边界回写覆盖。
    // 重新点词/拖词选区时清零，时间重新按词区间走。
    bool preciseSelection = false;
    int waveAnchorWord = -1;   // 波形词条轨道按下时的锚点词（拖动生成选区用）

    // 波形右上角缩放按钮（－ / ＋ / ⤢ 全览）
    juce::TextButton zoomOutButton, zoomInButton, zoomFitButton;
    bool waveAudioLoaded() const { return thumbnail.getTotalLength() > 0.0; }

    // 波形区几何：整体含底部词条；词条点击/拖选词与台词区双向同步
    juce::Rectangle<int> waveBody() const { return waveArea.withTrimmedBottom (waveWordStripH); }
    static constexpr int waveWordStripH = 30;
    // 已应用段底部的循环色条：绘制与命中共用这一套几何。色条只有 12px 高，只按色条
    // 本身命中很容易点成「放播放指针」，所以命中带向上多算 loopBarGrabAbove 几条像素；
    // 不向下侵到词条行，点词仍然算点词。
    static constexpr int loopBarH        = 12;
    static constexpr int loopBarGrabAbove = 10;
    int loopBarTop() const { return waveBody().getBottom() - loopBarH; }
    int  wordAtWaveX (juce::Point<int> p) const;

    // 波形横向视窗（Nectar 式放大）：只渲染 [viewStart, viewEnd] 这段时间，
    // 滚轮缩放、Shift+滚轮平移、选词自动贴合、播放自动跟随、双击恢复全览。
    double viewStart = 0.0;
    double viewEnd   = 0.0;
    double waveTimeToX (double t) const;   // 秒 → 波形主体 x
    double xToWaveTime (int x) const;      // x → 秒
    void   setWaveView (double s, double e);
    void   zoomWaveCentred (double factor);   // 以选区中心为锚点缩放（无选区=视窗中心）
    void   fitWaveAll();
    void   fitViewToSelection();
    void   ensurePlayheadVisible();
    void   updateWordRangeFromTime();   // 拖把手后：按时间范围反推命中的词区间
    struct WaveSelectionPixels
    {
        bool valid = false;
        int x0 = 0, x1 = 0, visL = 0, visR = 0;
    };
    WaveSelectionPixels waveSelectionPixels() const;
    struct WaveWordLayoutItem { int wordIndex = 0; int x = 0; int w = 0; };
    std::vector<WaveWordLayoutItem> computeWaveWordStrip() const;
    juce::Point<int> selectionPlayButtonPos() const; // 试听按钮位置（绘制与命中同一套算法）
    int  selectionPlayButtonRadius() const;          // 按钮半径：选区窄时一起缩小，保证不跑出选区

    // ---- 悬停发光样式（须先于按钮构造、后于按钮销毁） ----
    GlowButtonLookAndFeel glowLookAndFeel;

    // ---- 文件选择 ----
    // 三个入口各用自己的实例：共用一个成员时，后开的对话框会被先开那个的回调
    // reset() 掉（导入音频 / 导出 / 添加扫描文件夹 / 工程另存为会互踩）。
    std::unique_ptr<juce::FileChooser> importChooser, exportChooser, folderChooser;
    std::unique_ptr<juce::FileChooser> saveAsChooser, openProjectChooser;
    double lastCubaseBpm = 120.0;

    // ---- 音频 ----
    // audioBuffer 必须声明在 thumbnailCache / thumbnail 之前：AudioThumbnail 后台线程
    // 持有 audioBuffer 裸指针，逆序析构须先销毁缩略图再释放缓冲区。
    juce::AudioFormatManager formatManager;
    std::unique_ptr<juce::AudioBuffer<float>> audioBuffer;
    juce::AudioThumbnailCache thumbnailCache { 2 };
    juce::AudioThumbnail thumbnail;
    double sampleRate = 0.0;
    juce::File currentAudioFile;
    // 响度归一化：备份原始采样，供「右键恢复原始响度」用。导入新音频即丢弃。
    std::unique_ptr<juce::AudioBuffer<float>> originalAudioBuffer;
    juce::String loudnessSummary;   // 状态栏/自检读取的最近一次处理结果
    int  thumbnailGeneration = 0;   // 每次改写采样递增，强制缩略图缓存失效并重画波形
    // 当前关联的 .vmp（保存过或打开过就有）：左键「保存」就地更新它；
    // 换导入新音频就清掉，免得把旧工程悄悄覆盖掉。
    juce::File currentProjectFile;

    // ---- ASR 结果 ----
    std::vector<Word> words;
    std::vector<Phrase> phrases;
    juce::String transcriptText;   // 识别全文（含标点）：分句优先按它的标点走
    std::vector<juce::String> wordPunct; // 与 words 一一对应：该词后面紧跟的原文标点（可为空）

    // ---- 选区 / Moments ----
    int selFirst = -1;
    int selLast  = -1;
    // 点击光标：只定位播放指针，不产生选区（拖动才生成 selFirst/selLast 选区）
    int  caretWord = -1;
    bool caretVisible = true;
    int  blinkTicks = 0;

    // ---- 搜索命中等值映射 ----
    // searchFlat：词表按顺序拼接并统一小写（忽略标点/空白）；searchFlatToWord[k] = 该字符所属词下标。
    // 命中区间以「词」为单位记录，跨词短语、被标点/空格分隔的原文都能对上。
    juce::String searchFlat;
    std::vector<int> searchFlatToWord;
    std::vector<std::pair<int, int>> searchMatches;  // 命中区间 [firstWord,lastWord]，按出现顺序
    int activeMatch = -1;                            // 当前定位到第几个命中
    juce::String searchAppliedQuery;                 // 上述结果对应的查询（已归一化）
    bool searchResultsDirty = false;                 // 词表变化后置真，下次搜索重建索引
    void invalidateSearchIndex ();                   // 词表变了：旧命中作废（否则高亮错位到别的词）
    void rebuildSearchFlat();
    void scanSearchMatches (const juce::String& pattern);
    void gotoSearchMatch (int matchIndex);
    double selStart = 0.0;
    double selEnd   = 0.0;
    Moment current;
    std::vector<BakedMoment> moments;

    // ---- VST3 宿主 ----
    // pluginFormatManager 必须声明在 retiredInstances / exportOwnedInstances 之前，
    // 保证析构时先释放所有插件实例再销毁 VST3PluginFormat 工厂。
    juce::AudioPluginFormatManager pluginFormatManager;
    juce::KnownPluginList knownPluginList;
    std::atomic<bool> pluginsScanning { false };

    // 退休实例池：清槽/切段拆下来的插件实例先放这里，等下次同 identifier 复用。
    // defaultPluginStates 记录每款插件首次创建时的出厂默认状态，复用进新槽时恢复默认参数。
    std::vector<std::unique_ptr<juce::AudioPluginInstance>> retiredInstances;
    std::map<juce::String, juce::MemoryBlock> defaultPluginStates;
    std::vector<std::unique_ptr<juce::AudioPluginInstance>> exportOwnedInstances;
    std::shared_ptr<std::atomic<bool>> exportCancel;

    std::unique_ptr<ScanOverlay>   scanOverlay;
    std::unique_ptr<PluginChooser> pluginChooser;
    std::shared_ptr<ScanState>     scanState;
    std::thread                    scanThread;
    unsigned scanGeneration = 0;   // 每次 scanPlugins +1；被放弃的旧线程回传时据此忽略
    int pendingChooserSlot  = -1;  // 扫描期间点了槽位：扫完自动弹出选择列表
    bool quitAfterScan = false;     // --quit-after-scan：维护用，扫完即退出
    // ---- 内嵌 MCP 服务器（127.0.0.1 回环，Agent 控制入口）----
    std::unique_ptr<McpServer> mcpServer;
    bool selfTestRun = false;       // 任一 --test-* / --preview-selftest：自检不落盘用户声卡设置
    std::unique_ptr<juce::XmlElement> listBeforeFullRescan;   // 全量重扫前的缓存，取消时据此合并

    // ---- 阶段 4：后台任务 ----
    std::unique_ptr<std::thread> wordThread;
    std::atomic<bool> busy { false };
    std::unique_ptr<TaskOverlay> taskOverlay;   // 识别时盖在界面上的进度条
    std::shared_ptr<AsrState>    asrState;      // 与识别线程共享的进度状态（析构时请它取消子进程）
    juce::String asrTracePath;                  // --test-asr-progress=<json>：记录进度采样序列

    // 识别档位：CrispASR GPU=Q8_0 / CPU=Q4_K；热词注入只千问支持
#ifdef VM_CPU_ONLY
    bool asrUseCpu  = true;   // CPU-only 版：固定 CPU，档位不可切换
#else
    bool asrUseCpu  = false;
#endif
    juce::String asrHotwords;

    // ---- 选区试听 ----
    juce::AudioDeviceManager deviceManager;
    juce::AudioSourcePlayer sourcePlayer;
    // 每次 attach/stop 都 +1：投递到消息线程后才跑到的 onFinished 据此识别
    // 「我已被新的播放取代」，否则会误停用户刚开始的下一次播放。
    unsigned playbackGeneration = 0;
    std::unique_ptr<SelectedRangeSource> playbackSource;
    std::atomic<bool> playing { false };
    bool audioCallbackAdded = false;
    // 武装的循环段（紫色条 + 循环符号）：点色条设置/撤销。是「持久状态」——
    // stopPlayback 不清它，从外面播进这段会驻留循环；只有再点同一条、复位、
    // 清除该段、改词、导入/打开工程才归 -1。
    int loopingMoment = -1;
    int  lastTimelineLayers = 0;   // 上次整段播放挂上的效果区间数（调试/自检用）
    int  lastTimelinePlugins = 0;  // 上次整段播放成功实例化的插件个数（调试/自检用）
    double playheadSec = 0.0;

    // ---- 界面 ----
    // 右键弹出菜单的按钮：识别词（档位/热词）与插件（扫描/路径）共用
    class MenuButton : public juce::TextButton
    {
    public:
        using juce::TextButton::TextButton;
        void mouseDown (const juce::MouseEvent& e) override
        {
            if (e.mods.isPopupMenu() || e.mods.isRightButtonDown())
            {
                if (onMenu) onMenu();
                return;                      // Button::mouseUp 不会因右键触发 clicked
            }
            juce::TextButton::mouseDown (e);
        }
        std::function<void()> onMenu;
    };
    // 搜索框里的空格 = 播放 / 停止。用户搜完词时光标已经定好，直接按空格就该听到；
    // 焦点在 TextEditor 里时按键不会冒泡到 MainComponent::keyPressed，所以只能在这里接。
    // 搜的是中文词，本来也不需要往搜索框里打空格。
    class SearchEditor : public juce::TextEditor
    {
    public:
        bool keyPressed (const juce::KeyPress& k) override
        {
            if (k == juce::KeyPress::spaceKey)
            {
                if (onSpace) onSpace();
                return true;
            }
            return juce::TextEditor::keyPressed (k);
        }
        std::function<void ()> onSpace;
    };

    MenuButton asrButton           { juce::String::fromUTF8("识别") };
    juce::Label asrModeLabel       { "asrModeLabel", juce::String::fromUTF8("GPU") };  // 当前档位：显示在「识别」按钮内右侧
    juce::TextButton importButton  { juce::String::fromUTF8("导入") };
    MenuButton loudnessButton      { juce::String::fromUTF8("响度") };  // 左键：逐窗拉平到 -16 LUFS；右键：恢复原始响度
    MenuButton pluginsButton       { juce::String::fromUTF8("插件") };
    juce::TextButton audioDeviceButton { juce::String::fromUTF8("声卡") };  // 音频输出设备选择（含 ASIO）
    std::unique_ptr<juce::DocumentWindow> deviceWindow;   // 「声卡设置」窗口（开着时非空）
    MenuButton exportButton        { juce::String::fromUTF8("导出") };   // 左键导出 WAV，右键导出 Cubase 导航轨
    MenuButton saveButton          { juce::String::fromUTF8("保存") };  // 左键存 .vmp，右键「另存为」
    juce::TextButton openButton    { juce::String::fromUTF8("打开") };  // 打开 .vmp
    SearchEditor searchBox;

    juce::Label listTitle { "listTitle", juce::String::fromUTF8("识别文本（点选 / 拖选 · 右键或双击可改词）") };
    juce::Viewport wordViewport;
    TranscriptPane transcript { *this };
    int lastScrolledWord = -1;

    juce::Label pluginTitle { "pluginTitle", juce::String::fromUTF8("选区的插件效果链") };

    juce::TextButton resetButton   { juce::String::fromUTF8("复位") };
    juce::TooltipWindow tooltipWindow;

    // Ctrl+点击控件本身 = 该控件归零；平时点击保持原操作。
    // 推子：Ctrl 点击回中（电平 0 dB / 声像 C），不进入拖动。
    class CtrlResetSlider : public juce::Slider
    {
    public:
        void resetByCtrl()
        {
            setValue (0.0, juce::dontSendNotification);
            if (onCtrlReset != nullptr) onCtrlReset();
        }
        void mouseUp (const juce::MouseEvent& e) override
        {
            // 在 mouseUp 取修饰键：mouseDown 时刻 JUCE 尚未同步系统 Ctrl 状态。
            auto m = juce::ModifierKeys (e.mods.getRawFlags()
                                         | juce::ModifierKeys::getCurrentModifiers().getRawFlags());
            const bool ctrl = m.isCtrlDown() || m.isCommandDown();
            if (ctrl)
            {
                auto saved = onValueChange;
                onValueChange = nullptr;   // 先让基类只清拖动状态，不写回点击位置的值
                juce::Slider::mouseUp (e);
                onValueChange = saved;
                resetByCtrl();
                return;
            }
            juce::Slider::mouseUp (e);
        }
        std::function<void()> onCtrlReset;
    };

    // 槽位：左键由 onClick 处理（已加载→直接开窗，空槽→选择器）；
    // 右键弹 slotMenu（更换 / 清空 / 显示界面）；Ctrl+左键清空该槽。
    class CtrlClearSlotButton : public juce::TextButton
    {
    public:
        void clearByCtrl() { if (onCtrlClear != nullptr) onCtrlClear(); }
        // 右键：JUCE 的 Button::mouseDown 不区分左右键，交基类会残留 down 状态，
        // 所以直接拦下来弹菜单，不让按钮进入按下态。
        void mouseDown (const juce::MouseEvent& e) override
        {
            if (e.mods.isPopupMenu())
            {
                if (onRightClick != nullptr) onRightClick();
                return;
            }
            juce::TextButton::mouseDown (e);
        }
        // 在 mouseUp 取修饰键（此刻已同步）。Ctrl 时仍走基类清理按钮 down 状态，
        // 但临时摘掉 onClick —— 否则 JUCE 的 sendClickMessage 会无条件调它、弹出 chooser。
        void mouseUp (const juce::MouseEvent& e) override
        {
            auto m = juce::ModifierKeys (e.mods.getRawFlags()
                                         | juce::ModifierKeys::getCurrentModifiers().getRawFlags());
            if (m.isCtrlDown() || m.isCommandDown())
            {
                auto saved = onClick;
                onClick = nullptr;
                juce::TextButton::mouseUp (e);   // 清 down 状态，onClick 已被摘掉
                onClick = saved;
                clearByCtrl();
                return;
            }
            juce::TextButton::mouseUp (e);
        }
        std::function<void()> onCtrlClear;
        std::function<void()> onRightClick;
    };
    std::array<CtrlClearSlotButton, 6> slotButtons;

    // 插槽左侧的小开关：点一下临时禁用 / 恢复该槽的插件。电源符号用路径自己画，
    // 不指望 Windows 字体里有 ⏻ 这个字形；禁用态再叠一道斜线，不靠颜色表态。
    class SlotBypassButton : public juce::Button
    {
    public:
        SlotBypassButton() : juce::Button (juce::String()) {}

        void setBypassed (bool b) { bypassed = b; repaint(); }
        bool isBypassed() const { return bypassed; }

        void paintButton (juce::Graphics& g, bool isHighlighted, bool isPressed) override
        {
            const auto area = getLocalBounds().toFloat();
            const float radius = juce::jmin (6.0f, area.getHeight() * 0.22f);

            auto fill  = isEnabled() ? Theme::surface : Theme::canvas;
            auto edge  = isEnabled() ? Theme::strongBorder : Theme::hairline;
            auto glyph = isEnabled() ? Theme::teal : Theme::textMuted;

            if (bypassed)              { fill = Theme::canvas; edge = Theme::strongBorder; glyph = Theme::textMuted; }
            else if (isHighlighted)    { fill = Theme::elevated; }
            if (isEnabled() && isPressed) fill = Theme::elevated;

            g.setColour (fill);
            g.fillRoundedRectangle (area, radius);
            g.setColour (edge);
            g.drawRoundedRectangle (area.reduced (0.5f), radius, 1.0f);

            const auto side = juce::jmin (area.getWidth(), area.getHeight()) * 0.44f;
            const juce::Rectangle<float> ring (area.getCentreX() - side * 0.5f,
                                               area.getCentreY() - side * 0.5f + side * 0.08f,
                                               side, side);
            const float stroke = juce::jmax (1.3f, side * 0.13f);
            g.setColour (glyph);
            // 顶部留口的圆弧 + 穿口的竖线（JUCE 9 的 Graphics 没有 drawArc，用 Path 描边）
            juce::Path arc;
            arc.addArc (ring.getX(), ring.getY(), ring.getWidth(), ring.getHeight(),
                        juce::MathConstants<float>::pi * 1.5f + 0.55f,
                        juce::MathConstants<float>::pi * 3.5f - 0.55f, true);
            g.strokePath (arc, juce::PathStrokeType (stroke));
            g.drawLine (area.getCentreX(), ring.getY() - side * 0.16f,
                        area.getCentreX(), ring.getCentreY() + side * 0.02f, stroke);
            if (bypassed)
                g.drawLine (area.getX() + area.getWidth() * 0.25f, area.getBottom() - area.getHeight() * 0.21f,
                            area.getRight() - area.getWidth() * 0.25f, area.getY() + area.getHeight() * 0.21f, stroke);
        }

    private:
        bool bypassed = false;
    };
    std::array<SlotBypassButton, 6> bypassButtons;

    // 电平 / 声像推子（作用于当前 Moment：插件链之后，试听与渲染一致）
    CtrlResetSlider levelSlider, panSlider;
    juce::Label levelLabel { "levelLabel", juce::String::fromUTF8("电平 (dB)") };
    juce::Label panLabel   { "panLabel",   juce::String::fromUTF8("声像 (L–R)") };

    juce::TextButton applyButton  { juce::String::fromUTF8("应用") };
    juce::TextButton removeButton { juce::String::fromUTF8("清除") };

    // 整段播放 transport（底部状态栏正中；只留图标，空格键同样可切换）
    juce::TextButton playAllButton  { juce::String::fromUTF8("▶") };
    juce::TextButton pauseAllButton { juce::String::fromUTF8("⏸") };

    juce::Label statusLabel;
    juce::Rectangle<int> toolbarArea, leftCardArea, rightCardArea, transportCapsuleArea;
    juce::Rectangle<int> waveArea;
    int waveThumbnailUpdates = 0;   // 自检：缩略图后台回调触发次数（导入后应有 >0 次）

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
