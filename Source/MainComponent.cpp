#include "MainComponent.h"
#include "McpServer.h"
#include "LoudnessNormalise.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#if JUCE_WINDOWS
 #include <dxgi.h>
 #pragma comment (lib, "dxgi.lib")
 #include <dwmapi.h>
 #undef max
 #undef min
#endif

//==============================================================================
// 「识别」GPU 档需要多少显存 —— 2026-11-29 查证的口径：
//   · 模型来源仓库 cstr/qwen3-asr-1.7b-GGUF 的模型卡：q4_k ≈ 1.5 GB、q8_0 ≈ 2.5 GB、
//     f16 ≈ 4.7 GB 并直接标注 "needs ~5 GB RAM"（音频塔固定 Q8_0）。
//   · 阿里 Qwen3-ASR-1.7B 官方 README：推荐 bfloat16（1.7B ≈ 3.4 GB）+ vLLM，
//     长音频建议 FlashAttention 2 来压显存。
//   · 本项目的 GPU 档还要同时加载 qwen3-forced-aligner-0.6b-q8_0（0.99 GB）出词级时间戳，
//     再加 CUDA context 与激活约 1 GB → 常驻约 4.5 GB。
// 所以门槛取 6 GB：低于这个值加载模型极易 OOM，用户只会看到一句"识别失败"，
// 不如在按下按钮时就说明白，并改用 CPU 档（Q4_K）。
// PopupMenu 的菜单面板是独立顶层窗口，不会自动继承 MainComponent 的 LookAndFeel ——
// 不显式把 L&F 递给菜单本身，弹出来就是 JUCE 默认的蓝灰（第一版只在 L&F 里 setColour 却没生效，就是这个原因）。
// JUCE 9 的 PopupMenu::Options 没有 withLookAndFeel，得用 PopupMenu::setLookAndFeel()。
void MainComponent::themeMenu (juce::PopupMenu& menu)
{
    menu.setLookAndFeel (&glowLookAndFeel);
}

void GlowButtonLookAndFeel::applyMenuColours()
{
    setColour (juce::PopupMenu::backgroundColourId,            Theme::surface);
    setColour (juce::PopupMenu::textColourId,                  Theme::textPrimary);
    setColour (juce::PopupMenu::headerTextColourId,            Theme::textSecondary);
    setColour (juce::PopupMenu::highlightedBackgroundColourId, Theme::amber);
    setColour (juce::PopupMenu::highlightedTextColourId,       Theme::canvas);
}

// 对话框统一成主界面暖棕深色。AlertWindow 是独立顶层窗口，不挂到本组件下，
// 光靠组件继承拿不到这套样式，所以创建时显式把本 L&F 装上去并直接刷面板色；
// 弹窗侧要配 withAssociatedComponent(this)——JUCE 9 只认「关联组件的 L&F」来创建对话框。
std::unique_ptr<juce::AlertWindow> GlowButtonLookAndFeel::createAlertWindowForOptions (const juce::MessageBoxOptions& opts)
{
    auto aw = juce::LookAndFeel_V4::createAlertWindowForOptions (opts);
    if (aw == nullptr)
        return aw;

    aw->setLookAndFeel (this);
    vmStyleAlertWindow (*aw);
    return aw;
}

MainComponent::AsrHardware MainComponent::probeAsrHardware()
{
    AsrHardware hw;
   #if JUCE_WINDOWS
    MEMORYSTATUSEX ms {};
    ms.dwLength = sizeof (ms);
    if (GlobalMemoryStatusEx (&ms)) hw.ramBytes = (juce::int64) ms.ullTotalPhys;

    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED (CreateDXGIFactory1 (__uuidof (IDXGIFactory1), (void**) &factory)))
    {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; SUCCEEDED (factory->EnumAdapters1 (i, &adapter)); ++i)
        {
            DXGI_ADAPTER_DESC1 d {};
            if (FAILED (adapter->GetDesc1 (&d))
                || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)     // 跳过 Microsoft 基本渲染适配器
            {
                adapter->Release();
                continue;
            }

            const auto name = juce::String (d.Description);
            const bool nv   = (d.VendorId == 0x10de);               // NVIDIA
            const auto vram = (juce::int64) d.DedicatedVideoMemory;

            if (nv)
            {
                if (! hw.hasNvidia || vram > hw.vramBytes)
                {
                    hw.hasNvidia  = true;
                    hw.vramBytes  = vram;
                    hw.adapter    = name.isNotEmpty() ? name : juce::String ("NVIDIA GPU");
                }
            }
            else if (! hw.hasNvidia && vram > hw.vramBytes)         // 没有 N 卡时留个"最大显存设备"作说明
            {
                hw.vramBytes = vram;
                hw.adapter   = name;
            }

            adapter->Release();
        }
        factory->Release();
    }
   #endif

    return hw;
}

bool MainComponent::gpuMeetsAsrRequirements (const AsrHardware& hw)
{
    return hw.hasNvidia && hw.vramBytes >= kAsrNeedVram;
}

juce::String MainComponent::asrHardwareText (const AsrHardware& hw)
{
    const auto gib = [] (juce::int64 bytes) { return juce::String ((double) bytes / (double) kAsrGib, 1); };

    if (hw.adapter.isEmpty())
        return juce::String::fromUTF8 ("本机：未检测到独立显卡，") + "可用显存 0 GB";

    if (! hw.hasNvidia)
        return juce::String::fromUTF8 ("本机：") + hw.adapter + "（非 NVIDIA，CrispASR 的 CUDA 后端用不上），显存 "
               + gib (hw.vramBytes) + " GB";

    return juce::String::fromUTF8 ("本机：") + hw.adapter + "，显存 " + gib (hw.vramBytes) + " GB";
}

//==============================================================================
// 「GPU 显存不足」提示框（自绘小窗，不用 juce::AlertWindow）。
// AlertWindow 的正文被摊满整块、按钮从右往左往里挤，标题 / 正文 / 按钮三条中轴各偏一边
// （观感就是"歪"），而且必须手动把窗口撑到 560×300 才不会压字，底下空一大片。
// 这里改成：标题、正文、按钮一律水平居中，高度按正文真正排出来的行数算，不留多余空白。
// 基类用 TopLevelWindow（AlertWindow 在 JUCE 9 里也是它的子类）：自绘无边框、带投影，
// 递一个 associatedComponent 过去就压在主管线窗口之上、不进任务栏。
class AsrNoticeDialog : public juce::TopLevelWindow
{
public:
    AsrNoticeDialog (const juce::String& titleText,
                     const juce::String& bodyText,
                     const juce::String& okLabel,
                     const juce::String& cancelLabel,
                     juce::Component* host)
        : TopLevelWindow (titleText, false), title (titleText), body (bodyText)
    {
        setWantsKeyboardFocus (true);

        // 顶层窗口不继承主组件的 L&F，不显式递过去按钮就是 JUCE 默认样式（没有悬停光晕、字体也不同）
        setLookAndFeel (host != nullptr ? &host->getLookAndFeel() : nullptr);

        titleFont = vmUiFont (16.0f);
        bodyFont  = vmUiFont (14.0f);

        okButton.setButtonText (okLabel);
        okButton.onClick = [this] { closeWith (1); };
        okButton.setColour (juce::TextButton::buttonColourId,  Theme::amber);   // 主按钮与工具栏「应用」同色系
        okButton.setColour (juce::TextButton::textColourOffId, Theme::canvas);
        okButton.setColour (juce::TextButton::textColourOnId,  Theme::canvas);

        cancelButton.setButtonText (cancelLabel);
        cancelButton.onClick = [this] { closeWith (0); };
        cancelButton.setColour (juce::TextButton::buttonColourId,  Theme::elevated);
        cancelButton.setColour (juce::TextButton::textColourOffId, Theme::textPrimary);
        cancelButton.setColour (juce::TextButton::textColourOnId,  Theme::textPrimary);

        addAndMakeVisible (okButton);
        addAndMakeVisible (cancelButton);
        // 只给一个按钮时（提示框），隐藏第二个按钮并把主按钮居中
        cancelButton.setVisible (! cancelLabel.isEmpty());

        buildBodyLayout();                       // 先排版，高度才知道要多少

        // JUCE 9 的 Button 没有 setFont，字号由 L&F 决定 → 宽度必须按 L&F 真正会用的字体量，量小了文字会被裁
        juce::Font btnFont = bodyFont;
        if (auto* v4 = dynamic_cast<juce::LookAndFeel_V4*> (&getLookAndFeel()))
            btnFont = v4->getTextButtonFont (okButton, kNoticeBtnH);

        okWidth     = buttonWidthFor (okLabel, btnFont);
        cancelWidth = buttonWidthFor (cancelLabel, btnFont);

        setSize (kNoticeW, desiredHeight());

        // 官方推荐顺序：构造时先不上桌面 → 认宿主 → 再 addToDesktop（省一次重建原生窗口）
        setAssociatedComponent (host);
        addToDesktop();
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (Theme::surface);
        g.setColour (Theme::strongBorder);
        g.drawRect (getLocalBounds().toFloat(), 1.0f);

        g.setColour (Theme::textPrimary);
        g.setFont (titleFont);
        g.drawFittedText (title, 0, kNoticePadTop, getWidth(), kNoticeTitleH,
                          juce::Justification::centred, 1);

        bodyLayout.draw (g, { (float) ((getWidth() - kNoticeBodyW) / 2),
                              (float) (kNoticePadTop + kNoticeTitleH + kNoticeGapTitle),
                              (float) kNoticeBodyW,
                              bodyHeight });
    }

    void resized() override
    {
        const bool twoButtons = cancelButton.isVisible();
        const int total = okWidth + (twoButtons ? cancelWidth + kNoticeBtnGap : 0);
        const int x = (getWidth() - total) / 2;          // 按钮作为一整条居中
        const int y = getHeight() - kNoticePadBot - kNoticeBtnH;
        okButton.setBounds (x, y, okWidth, kNoticeBtnH);
        if (twoButtons)
            cancelButton.setBounds (x + okWidth + kNoticeBtnGap, y, cancelWidth, kNoticeBtnH);
    }

    bool keyPressed (const juce::KeyPress& key) override
    {
        if (key == juce::KeyPress::returnKey) { closeWith (1); return true; }
        if (key == juce::KeyPress::escapeKey) { closeWith (0); return true; }
        return juce::Component::keyPressed (key);
    }

private:
    // 版式常量：逻辑像素，JUCE 会随 DPI 整体缩放
    static constexpr int kNoticeW        = 500;   // 正文一整句放得下，两侧还留 ~50px 呼吸
    static constexpr int kNoticePadX     = 32;
    static constexpr int kNoticePadTop   = 24;
    static constexpr int kNoticePadBot   = 24;
    static constexpr int kNoticeTitleH   = 26;
    static constexpr int kNoticeGapTitle = 14;
    static constexpr int kNoticeGapBody  = 22;
    static constexpr int kNoticeBtnH     = 34;
    static constexpr int kNoticeBtnGap   = 14;
    static constexpr int kNoticeBodyW    = kNoticeW - kNoticePadX * 2;

    void buildBodyLayout()
    {
        juce::AttributedString as (body);
        as.setFont (bodyFont);
        as.setColour (Theme::textPrimary);
        as.setJustification (juce::Justification::centred);
        as.setLineSpacing (0.28f);          // 中文正文别挤成一坨
        bodyLayout.createLayout (as, static_cast<float> (kNoticeBodyW));
        bodyHeight = juce::jmax (20.0f, bodyLayout.getHeight());
    }

    int buttonWidthFor (const juce::String& text, const juce::Font& font) const
    {
        return juce::jlimit (72, 168, juce::GlyphArrangement::getStringWidthInt (font, text) + 40);
    }

    int desiredHeight() const
    {
        return kNoticePadTop + kNoticeTitleH + kNoticeGapTitle
             + (int) bodyHeight + kNoticeGapBody + kNoticeBtnH + kNoticePadBot;
    }

    void closeWith (int result)
    {
        if (closing) return;
        closing = true;
        exitModalState (result);   // enterModalState 的 deleteWhenDismissed 负责删掉自己
    }

    juce::String title, body;
    juce::Font titleFont, bodyFont;
    juce::TextLayout bodyLayout;
    float bodyHeight = 0.0f;
    int okWidth = 84, cancelWidth = 84;
    bool closing = false;
    juce::TextButton okButton, cancelButton;
};

void MainComponent::confirmAsrCpuFallback (bool runAfterConfirm)
{
    // 文案两句：差在哪 + 改用 CPU 会怎样。6 GB 这个数字的依据写在上面 kAsrNeedVram 的注释里，
    // 不必把出处摊在对话框上。
    const juce::String br = "\n\n";
    juce::String msg;
    msg << juce::String::fromUTF8 ("GPU 需要显存大于 6G 的 NVIDIA 显卡。")
        << br
        << juce::String::fromUTF8 ("改用 CPU 可以继续识别：慢一些、识别质量略低一点，其他功能不受影响。");

    auto* box = new AsrNoticeDialog (juce::String::fromUTF8 ("GPU 显存不足"), msg,
                                     juce::String::fromUTF8 ("用 CPU 识别"),
                                     juce::String::fromUTF8 ("取消"), this);

    // 居中在主管线窗口上（不是整个屏幕）：主窗口被拖到半边时对话框才不会跑偏
    box->centreAroundComponent (this, box->getWidth(), box->getHeight());

    box->setVisible (true);
    box->toFront (true);

    // deleteWhenDismissed=true：关窗时先删对话框，再回调 —— 所以回调里不能碰 box，
    // 也正因如此，切档位 / 开识别这些活儿必须放在回调里做（否则识别遮罩会被还没退出模态的对话框挡住）。
    juce::Component::SafePointer<MainComponent> safeThis (this);
    box->enterModalState (true, juce::ModalCallbackFunction::create ([safeThis, runAfterConfirm] (int result)
    {
        if (safeThis == nullptr || result != 1) return;
        safeThis->asrUseCpu = true;
        safeThis->saveAsrSettings();
        safeThis->updateAsrModeLabel();
        safeThis->setStatus (runAfterConfirm
                                 ? juce::String::fromUTF8 ("显卡不足，已改用 CPU 档识别")
                                 : juce::String::fromUTF8 ("显卡不足，已切到 CPU 档"));
        if (runAfterConfirm)
            safeThis->runASRWith (true, safeThis->asrHotwords);
    }), true);
}

void MainComponent::showNoSelectionNotice()
{
    // 空槽左键的原有行为不变：没有选区就不加载插件。但状态栏文字容易被忽略，
    // 这里补一个和显存不足同款的自绘提示框，把「先选词」这一步说清楚。
    setStatus (juce::String::fromUTF8 ("请先点选一段词（或拖选连续词），再给这个选区加载插件"));

    auto* box = new AsrNoticeDialog (
        juce::String::fromUTF8 ("尚未选择台词"),
        juce::String::fromUTF8 ("点击插槽前，需要先指定这段插件要作用在哪几个词上。\n\n"
                                "请在左侧台词区点选一个词，或按住鼠标拖选连续多个词，然后点击插槽加载插件。"),
        juce::String::fromUTF8 ("知道了"), {}, this);
    box->centreAroundComponent (this, box->getWidth(), box->getHeight());
    box->setVisible (true);
    box->toFront (true);
    box->enterModalState (true, nullptr, true);
}

//==============================================================================
MainComponent::MainComponent()
    : thumbnail (512, formatManager, thumbnailCache)
{
    // AudioThumbnail 在后台线程分块扫描波形，完成后以 ChangeBroadcaster 通知。
    // 必须监听并重绘，否则导入后波形数据虽已生成，界面要等到别的操作引发重绘才显示。
    thumbnail.addChangeListener (this);

    formatManager.registerBasicFormats();
    juce::addDefaultFormatsToManager (pluginFormatManager);
    initAudioDevices();

    setLookAndFeel (&glowLookAndFeel);   // 所有子按钮继承悬停光晕样式
    glowLookAndFeel.applyMenuColours();  // 弹出菜单也统一到主界面色调

    addAndMakeVisible (importButton);
    addAndMakeVisible (loudnessButton);
    addAndMakeVisible (asrButton);
    addAndMakeVisible (saveButton);
    addAndMakeVisible (openButton);
    addAndMakeVisible (pluginsButton);
    addAndMakeVisible (audioDeviceButton);
    addAndMakeVisible (exportButton);
    addAndMakeVisible (searchBox);
    addAndMakeVisible (listTitle);
    addAndMakeVisible (wordViewport);
    addAndMakeVisible (pluginTitle);
    addAndMakeVisible (resetButton);
    addAndMakeVisible (applyButton);
    addAndMakeVisible (removeButton);
    addAndMakeVisible (playAllButton);
    addAndMakeVisible (pauseAllButton);
    addAndMakeVisible (statusLabel);

    for (int i = 0; i < 6; ++i)
    {
        slotButtons[i].setButtonText (juce::String::fromUTF8("＋ 槽 ") + juce::String (i + 1) + juce::String::fromUTF8(" · 点击加载插件"));
        slotButtons[i].onClick = [this, i] { loadPluginForSlot (i); };
        slotButtons[i].onCtrlClear = [this, i] { clearSlot (i); };
        slotButtons[i].onRightClick = [this, i] { slotMenu (i); };
        slotButtons[i].setTooltip (juce::String::fromUTF8 ("点击加载插件；按住 Ctrl 点击清空此槽"));
        addAndMakeVisible (slotButtons[i]);

        // 左侧小开关：临时禁用这一槽的插件（实例与参数都留着，随时可恢复）
        bypassButtons[i].onClick = [this, i] { toggleSlotBypass (i); };
        addAndMakeVisible (bypassButtons[i]);
    }

    loadAsrSettings();
    // 便携版分「纯 GPU / 纯 CPU」两个目录，档位由版本固定，按钮上不再显示 GPU/CPU 字样。
    // asrModeLabel 保留为隐藏对象（自检仍查它不挂载），不进按钮可视树、不占绘制。
    asrButton.setTooltip (juce::String::fromUTF8 ("识别干声中的词。"));

    importButton.onClick  = [this] { importAudio(); };
    loudnessButton.onClick = [this]
    {
        const auto msg = normaliseLoudness (-16.0, 18.0, false);
        if (msg.isNotEmpty()) setStatus (msg);
    };
    loudnessButton.onMenu = [this]
    {
        juce::PopupMenu m;
        m.addSectionHeader (juce::String::fromUTF8 ("响度处理"));
        m.addItem (1, juce::String::fromUTF8 ("逐窗拉平到 -16 LUFS（±18 dB）"));
        m.addItem (2, juce::String::fromUTF8 ("恢复导入时的原始响度"), originalAudioBuffer != nullptr);
        juce::Component::SafePointer<MainComponent> safeThis (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&loudnessButton),
            [safeThis] (int id)
            {
                if (safeThis == nullptr || id == 0) return;
                const bool restore = (id == 2);
                const auto msg = safeThis->normaliseLoudness (-16.0, 18.0, restore);
                if (msg.isNotEmpty()) safeThis->setStatus (msg);
            });
    };
    loudnessButton.setTooltip (juce::String::fromUTF8 (
        "左键：逐窗把干声忽大忽小的段落拉平到 -16 LUFS（最大 ±18 dB），波形同步刷新。\n"
        "右键：恢复导入时的原始响度。\n"
        "处理只改本次载入的音频，导出与试听都会带上；识别仍按磁盘原文件。"));
    asrButton.onClick     = [this] { runASR(); };
    // 识别右键菜单已去掉：档位由版本固定，不再提供 GPU/CPU 切换。
    // 「插件」按钮：左右键都弹出原菜单栏「插件」菜单；原「处理」菜单不再提供
    pluginsButton.onClick = [this] { if (! pluginsScanning.load() && ! busy.load()) scanPlugins (false); };
    pluginsButton.onMenu  = [this] { pluginMenu(); };
    audioDeviceButton.onClick = [this] { openDeviceSettings(); };
    audioDeviceButton.setTooltip (juce::String::fromUTF8 (
        "选择音频输出设备（含 ASIO 驱动）\n可切换 系统默认 / WASAPI / ASIO，并调整采样率与缓冲区"));
    pluginsButton.setTooltip (juce::String::fromUTF8 (
        "左键：扫描新增插件；右键：打开菜单（全部重新扫描、管理扫描路径）。"));
    exportButton.onClick  = [this] { exportAudio(); };
    exportButton.onMenu   = [this] { exportMenu(); };
    exportButton.setTooltip (juce::String::fromUTF8 (
        "左键：导出处理后 WAV；右键：导出 Cubase 导航轨（.dawproject，可指定工程 BPM）。"));
    saveButton.onClick    = [this] { saveProject (false); };
    saveButton.onMenu     = [this] { saveMenu(); };
    openButton.onClick    = [this] { openProject(); };
    saveButton.setTooltip (juce::String::fromUTF8 (
        "保存：把识别文本、词表时间戳和当前插件状态（含参数、电平/声像）存成 .vmp 工程，\n"
        "并把原始音频复制到同一目录。右键：另存为。"));
    openButton.setTooltip (juce::String::fromUTF8 (
        "打开：读回 .vmp 工程——音频、识别文本、各段已应用插件与参数一起回来，不需要重新识别。"));
    applyButton.onClick   = [this] { applyMoment(); };
    removeButton.onClick  = [this] { removeMoment(); };
    removeButton.setTooltip (juce::String::fromUTF8 (
        "清除：清掉当前机架（6 个插槽的插件、电平/声像）。\n"
        "若选区或光标落在已应用的词段上，同时删除该段的已应用记录。"));
    // 复位是全局清空、不可撤销：先弹确认框，确认后才执行 resetSection()
    resetButton.onClick   = [this]
    {
        // withXxx 返回副本（nodiscard），必须链式一次性构造
        const auto options = juce::MessageBoxOptions()
            .withTitle (juce::String::fromUTF8 ("确认复位"))
            .withMessage (juce::String::fromUTF8 (
                "复位将执行以下操作，且无法撤销：\n\n"
                "• 停止播放\n"
                "• 清空 6 个插槽里的全部插件\n"
                "• 删除所有词段的已应用效果记录\n"
                "• 去掉识别文档的所有选区\n"
                "• 电平回 0 dB、声像回居中\n\n"
                "确定要复位吗？"))
            .withButton (juce::String::fromUTF8 ("复位"), 1)
            .withButton (juce::String::fromUTF8 ("取消"), 0)
            .withAssociatedComponent (this);   // 让它取本组件的 LookAndFeel，配色与主界面一致
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::AlertWindow::showAsync (options, [safeThis] (int result)
        {
            if (safeThis != nullptr && result == 1)
                safeThis->resetSection();
        });
    };
    resetButton.setTooltip (juce::String::fromUTF8 (
        "复位：清除识别文档的所有选区与已应用效果，\n"
        "清空 6 个槽，电平回 0 dB、声像回居中。"));
    playAllButton.onClick  = [this] { if (! playing.load()) playAll(); };
    pauseAllButton.onClick = [this] { if (playing.load())   stopPlayback(); };
    setWantsKeyboardFocus (true);   // 空格键播放/停止

    // 钛金石墨按钮层级：普通控件=深石墨面，主动作=香槟金实心，导出=香槟金描边高亮
    auto styleButton = [] (juce::TextButton& b, bool primary = false)
    {
        if (primary)
        {
            b.setColour (juce::TextButton::buttonColourId, Theme::amber);
            b.setColour (juce::TextButton::buttonOnColourId, Theme::amber);
            b.setColour (juce::TextButton::textColourOffId, Theme::amberText);
            b.setColour (juce::TextButton::textColourOnId, Theme::amberText);
        }
        else
        {
            b.setColour (juce::TextButton::buttonColourId, Theme::surface);
            b.setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
            b.setColour (juce::TextButton::textColourOffId, Theme::textPrimary);
            b.setColour (juce::TextButton::textColourOnId, Theme::textPrimary);
        }
    };
    styleButton (importButton); styleButton (loudnessButton); styleButton (asrButton); styleButton (pluginsButton);
    styleButton (audioDeviceButton);
    styleButton (exportButton); styleButton (saveButton); styleButton (openButton);
    exportButton.getProperties().set ("vmAccentOutline", true);
    exportButton.setColour (juce::TextButton::textColourOffId, Theme::amberBright);
    exportButton.setColour (juce::TextButton::textColourOnId, Theme::amberBright);
    styleButton (applyButton, true);
    styleButton (removeButton);
    styleButton (resetButton);
    resetButton.setColour (juce::TextButton::textColourOffId, Theme::amber);
    resetButton.setColour (juce::TextButton::textColourOnId, Theme::amberBright);
    for (auto& b : slotButtons) styleButton (b);
    styleButton (playAllButton);  styleButton (pauseAllButton);
    playAllButton.setColour (juce::TextButton::textColourOffId, Theme::amberBright);
    playAllButton.setTooltip (juce::String::fromUTF8 ("播放（空格键同样可切换）"));
    pauseAllButton.setTooltip (juce::String::fromUTF8 ("暂停（空格键同样可切换）"));

    // 波形缩放按钮：可见、可点，滚轮之外的入口（放在波形右上角）
    zoomOutButton.setButtonText  (juce::String::fromUTF8 ("－"));
    zoomInButton.setButtonText   (juce::String::fromUTF8 ("＋"));
    zoomFitButton.setButtonText  (juce::String::fromUTF8 ("全览"));
    for (auto* b : { &zoomOutButton, &zoomInButton, &zoomFitButton })
    {
        b->setColour (juce::TextButton::buttonColourId, Theme::surface);
        b->setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
        b->setColour (juce::TextButton::textColourOffId, Theme::textPrimary);
        b->setColour (juce::TextButton::textColourOnId, Theme::textPrimary);
        addAndMakeVisible (b);
        b->setVisible (false);
    }
    zoomOutButton.onClick = [this] { if (waveAudioLoaded()) zoomWaveCentred (1.8); };
    zoomInButton.onClick  = [this] { if (waveAudioLoaded()) zoomWaveCentred (0.55); };
    zoomFitButton.onClick = [this] { if (waveAudioLoaded()) fitWaveAll(); };

    searchBox.setTextToShowWhenEmpty (juce::String::fromUTF8("搜索台词…"), Theme::textMuted);
    searchBox.setFont (vmUiFont (12.5f));
    searchBox.setIndents (10, 0);
    searchBox.setJustification (juce::Justification::centredLeft);
    searchBox.setColour (juce::TextEditor::backgroundColourId, Theme::surface);
    searchBox.setColour (juce::TextEditor::textColourId, Theme::textPrimary);
    searchBox.setColour (juce::TextEditor::outlineColourId, Theme::hairline);
    searchBox.setColour (juce::TextEditor::focusedOutlineColourId, Theme::amber);
    searchBox.setColour (juce::TextEditor::highlightColourId, Theme::amber.withAlpha (0.32f));
    searchBox.setColour (juce::CaretComponent::caretColourId, Theme::amber);
    // 输入即搜：全文高亮；首次命中时把光标 + 播放指针移到第一个命中处。
    // Enter / Shift+Enter 在命中之间前后跳转。
    searchBox.onTextChange = [this] { applySearch (true); };
    searchBox.onReturnKey  = [this]
    {
        const auto mods = juce::Desktop::getInstance().getMainMouseSource().getCurrentModifiers();
        stepSearchMatch (mods.isShiftDown() ? -1 : 1);
    };
    searchBox.setReturnKeyStartsNewLine (false);
    searchBox.onEscapeKey  = [this] { searchBox.clear(); applySearch (false); };
    // 搜完词时光标就停在搜索框里，空格必须能直接播（按键不会冒泡到 MainComponent::keyPressed）
    searchBox.onSpace      = [this] { togglePlayFromPlayhead(); };
    wordViewport.setViewedComponent (&transcript, false);
    wordViewport.setScrollBarsShown (true, false);
    wordViewport.setScrollBarThickness (10);
    wordViewport.getVerticalScrollBar().setColour (juce::ScrollBar::thumbColourId, Theme::strongBorder);
    wordViewport.getVerticalScrollBar().setColour (juce::ScrollBar::backgroundColourId, juce::Colours::transparentBlack);

    statusLabel.setText (juce::String::fromUTF8("就绪 — 导入一条干声开始"), juce::dontSendNotification);
    statusLabel.setColour (juce::Label::textColourId, Theme::textSecondary);
    listTitle.setColour (juce::Label::textColourId, Theme::textSecondary);
    pluginTitle.setColour (juce::Label::textColourId, Theme::textSecondary);

    // 电平 / 声像推子：作用于当前 Moment（插件链之后），试听与渲染一致
    for (auto* l : { &levelLabel, &panLabel })
    {
        l->setColour (juce::Label::textColourId, Theme::textSecondary);
        l->setFont (vmUiFont (13.0f));
    }
    levelSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    levelSlider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
    levelSlider.setRange (-24.0, 12.0, 0.1);
    addAndMakeVisible (levelSlider);
    panSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    panSlider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
    panSlider.setRange (-1.0, 1.0, 0.01);
    addAndMakeVisible (panSlider);
    for (auto* s : { &levelSlider, &panSlider })
    {
        s->setColour (juce::Slider::trackColourId, Theme::strongBorder);
        s->setColour (juce::Slider::thumbColourId, Theme::amber);
        s->setColour (juce::Slider::rotarySliderFillColourId, Theme::amber);
        s->onValueChange = [this] { gainPanChanged(); };
    }
    // Ctrl 点击推子本身：回中（setValue=0 已做），这里把值写回 current / 已应用记录 / 实时试听。
    levelSlider.onCtrlReset = [this] { gainPanChanged(); };
    panSlider.onCtrlReset   = [this] { gainPanChanged(); };
    levelSlider.setTooltip (juce::String::fromUTF8 ("拖动调节电平；按住 Ctrl 点击归零到 0.0 dB"));
    panSlider.setTooltip   (juce::String::fromUTF8 ("拖动调节声像；按住 Ctrl 点击回到 C 居中"));
    addAndMakeVisible (levelLabel);
    addAndMakeVisible (panLabel);
    syncGainPanControls();

    setOpaque (true);
    startTimer (120);
    setSize (1280, 800);

    // 插件缓存：有则秒开；没有（首次启动）则窗口出来后自动在后台扫描。
    // 维护用命令行：VoxMoments.exe --scan-plugins [--rescan-plugins] [--quit-after-scan]
    loadPluginList();
    // 上次全量重扫中途退出遗留的旁路快照：丢弃
    getPluginListFile().withFileExtension ("scanning.xml").deleteFile();
    const auto cliArgs = juce::JUCEApplication::getCommandLineParameterArray();
    for (const auto& a : cliArgs)
        if (a.startsWith ("--test-") || a == "--preview-selftest" || a == "--mcp-selftest")
            { selfTestRun = true; break; }
    quitAfterScan = cliArgs.contains ("--quit-after-scan");
    const bool cliScan = cliArgs.contains ("--scan-plugins");

    if (cliScan || knownPluginList.getNumTypes() == 0)
    {
        const bool full = cliArgs.contains ("--rescan-plugins");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (600, [safeThis, full]
        {
            if (safeThis != nullptr) safeThis->scanPlugins (full);
        });
    }
    refreshSlotButtons();


#if VM_ENABLE_SELFTESTS
    runCliSelfTestsIfRequested();
#endif

    // ------------------------------------------------------------------
    // 内嵌 MCP 服务器（Streamable HTTP，127.0.0.1）：Agent 控制软件全部功能的入口。
    // 自检模式（--test-*）默认不起——避免并行跑用例抢端口；唯一例外 --mcp-selftest：
    // 照常起服务（mcp_probe.py 连的就是它），selfTestRun 依旧挡住一切落盘。
    // --no-mcp 一律禁用。端口读 %APPDATA%\VoxMoments\mcp.txt 的 `port=` 行，缺省 8732。
    {
        const bool wantMcp = ! cliArgs.contains ("--no-mcp")
                          && (! selfTestRun || cliArgs.contains ("--mcp-selftest"));
        if (wantMcp)
        {
            int mcpPort = 8732;
            const auto portFile = getMcpPortFile();
            juce::StringArray portLines;
            if (portFile.existsAsFile())
                portFile.readLines (portLines);
            for (const auto& line : portLines)
                {
                    const auto kv = line.trim();
                    if (kv.startsWith ("port="))
                    {
                        const int p = kv.fromFirstOccurrenceOf ("port=", false, false).trim().getIntValue();
                        if (p > 0 && p < 65536) mcpPort = p;
                    }
                }

            mcpServer = std::make_unique<McpServer> (mcpPort);
            // 工具一律在消息线程执行（在消息线程预先构造 SafePointer，避免后台 socket 线程
            // 首次构造时与主线程竞态懒初始化 WeakReference::Master::sharedPointer）。
            juce::Component::SafePointer<MainComponent> safeForMcp (this);
            mcpServer->setToolHandler ([this] (const juce::String& toolName, const juce::var& args, bool& toolError)
                                       { return mcpToolCall (toolName, args, toolError); });
            mcpServer->setExecutor ([safeForMcp] (std::function<void()> fn)
            {
                juce::MessageManager::callAsync ([safeForMcp, fn = std::move (fn)]
                {
                    if (safeForMcp != nullptr) fn();
                });
            });

            if (mcpServer->startListening())
            {
                const auto cur = statusLabel.getText();
                setStatus ((cur.isNotEmpty() ? cur + "  ·  " : juce::String())
                           + "MCP 服务: http://127.0.0.1:" + juce::String (mcpPort) + "/mcp");
            }
            else
            {
                setStatus (juce::String::fromUTF8 ("MCP 服务未能启动：端口 ") + juce::String (mcpPort)
                           + juce::String::fromUTF8 (" 被占用（改 AppData 目录 mcp.txt 换端口，或关闭占用程序后重启）"));
                mcpServer.reset();
            }
        }
    }
}

MainComponent::~MainComponent()
{
    // MCP 先拆：内部 signalThreadShouldExit + abortPending → join accept 线程；
    // 返回后 socket 线程绝不会再碰任何成员，后面放心拆。
    mcpServer.reset();
    deviceWindow.reset();               // 设置窗口先收（它引用 deviceManager，此时成员还都在）
    if (! selfTestRun) saveDeviceSettings();   // 声卡选择兜底落盘；自检跑的不许污染用户设置

    // 关闭一切挂在 glowLookAndFeel 上的顶层模态弹层（确认框/提示框/右键菜单），
    // 防止 glowLookAndFeel 先于 ModalComponentManager 析构留下悬垂引用。
    juce::ModalComponentManager::getInstance()->cancelAllModalComponents();

    // 必须先清缩略图再释放 audioBuffer，防止 AudioThumbnail 后台线程读已释放内存
    thumbnail.removeChangeListener (this);
    thumbnail.clear();

    setLookAndFeel (nullptr);            // 先卸载，避免销毁期回绘到已释放的样式
    stopTimer();
    stopPlayback();

    // 扫描线程：请求取消并等待（卡死则分离，线程内不持有 this）
    cancelScanAndWait();

    // 选择对话框可能仍处于模态，先退出再销毁
    if (pluginChooser != nullptr)
    {
        pluginChooser->exitModalState (0);
        pluginChooser.reset();
    }

    // 识别 / 对齐线程：写下 .cancel 文件请脚本立刻杀掉 crispasr.exe（不留孤儿进程、不白等 5 秒）
    if (asrState != nullptr)
        requestTaskCancel (asrState);
    // 导出线程：只跑纯 DSP，置取消标志即可毫秒级退出，绝不在后台等消息线程（无死锁）
    if (exportCancel != nullptr)
        exportCancel->store (true);

    // 后台线程必须先 join 再销毁：joinable 的 std::thread 直接析构会触发 std::terminate
    if (wordThread != nullptr)
    {
        if (wordThread->joinable()) wordThread->join();
        wordThread.reset();
    }

    if (asrState != nullptr)
    {
        asrState->progressFile.deleteFile();
        juce::File (asrState->progressFile.getFullPathName() + ".cancel").deleteFile();
    }

    for (auto& s : current.slots)   releaseSlot (s, false);
    for (auto& inst : exportOwnedInstances)
        if (inst != nullptr) { inst->releaseResources(); inst->setNonRealtime (false); }
    exportOwnedInstances.clear();
    retiredInstances.clear();       // 显式先于 pluginFormatManager 释放池中全部插件实例
}


//==============================================================================
void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (Theme::canvas);

    // 1. 顶部工具栏底条（与标题栏无缝衔接）
    if (! toolbarArea.isEmpty())
    {
        g.setColour (Theme::toolbarBg);
        g.fillRect (toolbarArea);
        g.setColour (Theme::hairline);
        g.drawHorizontalLine (toolbarArea.getBottom() - 1, 0.0f, (float) getWidth());
    }

    // 2. 左侧台词卡片 & 右侧插件机架卡片（三层钛金石墨表面层次）
    auto drawCard = [&g] (const juce::Rectangle<int>& box, int headerH)
    {
        if (box.isEmpty()) return;
        const auto rf = box.toFloat().reduced (0.5f);
        g.setColour (Theme::panel);
        g.fillRoundedRectangle (rf, 10.0f);
        if (headerH > 0)
        {
            g.setColour (Theme::hairline.withAlpha (0.75f));
            g.drawHorizontalLine (box.getY() + headerH, rf.getX() + 10.0f, rf.getRight() - 10.0f);
        }
        g.setColour (Theme::hairline);
        g.drawRoundedRectangle (rf, 10.0f, 1.0f);
    };
    drawCard (leftCardArea, 36);
    drawCard (rightCardArea, 36);

    // 3. 底部走带胶囊底托
    if (! transportCapsuleArea.isEmpty())
    {
        const auto cf = transportCapsuleArea.toFloat();
        g.setColour (Theme::panel);
        g.fillRoundedRectangle (cf, cf.getHeight() * 0.5f);
        g.setColour (Theme::hairline);
        g.drawRoundedRectangle (cf.reduced (0.5f), cf.getHeight() * 0.5f, 1.0f);
    }

    // 4. 波形工作台卡片（外框圆角 10px + 凹槽深色波形底）
    const auto body = waveBody();
    {
        const auto wf = waveArea.toFloat().reduced (0.5f);
        g.setColour (Theme::waveBg);
        g.fillRoundedRectangle (wf, 10.0f);

        // 顶部时间尺底带
        {
            juce::Graphics::ScopedSaveState rulerClip (g);
            g.reduceClipRegion (waveArea.withHeight (18));
            g.setColour (Theme::panel);
            g.fillRoundedRectangle (wf, 10.0f);
        }
        g.setColour (Theme::hairline.withAlpha (0.7f));
        g.drawHorizontalLine (waveArea.getY() + 17, wf.getX() + 1.0f, wf.getRight() - 1.0f);
    }

    const double total = thumbnail.getTotalLength();

    if (total > 0.0)
    {
        // 视窗边界保护（音频刚载入时 viewEnd 可能仍是 0）
        if (viewEnd <= viewStart || viewEnd > total + 0.01)
            fitWaveAll();

        const double vLen  = viewEnd - viewStart;

        // 中心 0 电平参考线
        g.setColour (Theme::hairline.withAlpha (0.85f));
        g.drawHorizontalLine (body.getCentreY(), (float) body.getX() + 2.0f, (float) body.getRight() - 2.0f);

        g.setColour (Theme::waveFill);
        thumbnail.drawChannels (g, body.reduced (2, 18), viewStart, viewEnd, 1.0f);
        // ---- 顶部时间刻度尺（仅画视窗内的刻度，裁切在波形框内不溢出右边缘） ----
        {
            juce::Graphics::ScopedSaveState rulerTextClip (g);
            g.reduceClipRegion (body.reduced (2, 0));
            const double rawStep = vLen / 9.0;
            const double pow10 = std::pow (10.0, std::floor (std::log10 (juce::jmax (1e-6, rawStep))));
            double step = pow10;
            if (rawStep / pow10 >= 5.0) step = 5.0 * pow10;
            else if (rawStep / pow10 >= 2.0) step = 2.0 * pow10;

            const auto tickFont = vmUiFont (10.0f);
            g.setFont (tickFont);
            const int tickCount = (int) std::ceil (vLen / step) + 1;
            for (int k = 0; k <= tickCount; ++k)
            {
                const double t = std::ceil (viewStart / step) * step + k * step;
                if (t < viewStart || t > viewEnd) continue;
                const int tx = (int) waveTimeToX (t);
                if (tx < body.getX() || tx > body.getRight()) continue;

                if (k > 0)
                {
                    g.setColour (Theme::hairline.withAlpha (0.48f));
                    g.drawVerticalLine (tx, body.getY() + 17, body.getBottom());
                }
                g.setColour (Theme::textMuted);
                g.drawText (juce::String (t, step >= 1.0 ? 0 : (step >= 0.1 ? 1 : 2)) + "s",
                            tx + 4, body.getY() + 2, 60, 13, juce::Justification::centredLeft, false);
            }
        }

        const int barY = loopBarTop();
        {
            juce::Graphics::ScopedSaveState clipState (g);
            g.reduceClipRegion (body);
            for (const auto& m : moments)
            {
                if (!m.applied) continue;
                if (m.end < viewStart || m.start > viewEnd) continue;
                const auto x1 = (int) waveTimeToX (m.start);
                const auto x2 = (int) waveTimeToX (m.end);
                const bool isLoopingMoment = loopingMoment >= 0
                                          && loopingMoment < (int) moments.size()
                                          && &m == &moments[(size_t) loopingMoment];
                // 未武装：冰青碧色条；点一下武装成紫色 + 深色循环符号
                g.setColour (isLoopingMoment ? juce::Colour (0xff9b78e8) : Theme::teal);
                g.fillRoundedRectangle ((float) x1, (float) barY, (float) juce::jmax (3, x2 - x1), (float) loopBarH, 3.0f);

                if (isLoopingMoment && x2 - x1 >= 22)
                {
                    const int cx = juce::jlimit (body.getX() + 12, body.getRight() - 12, (x1 + x2) / 2);
                    const float cy = (float) barY + loopBarH * 0.5f;
                    const juce::Colour glyph = juce::Colour (0xff1b172a);
                    juce::Path hook;
                    hook.startNewSubPath (cx - 1.4f, cy - 4.0f);
                    hook.lineTo          (cx + 3.0f, cy - 4.0f);
                    hook.cubicTo (cx + 6.2f, cy - 4.0f, cx + 7.5f, cy - 2.2f, cx + 7.5f, cy - 0.2f);
                    hook.cubicTo (cx + 7.5f, cy + 2.0f, cx + 6.2f, cy + 3.7f, cx + 3.8f, cy + 3.7f);
                    hook.lineTo          (cx - 6.6f, cy + 3.7f);
                    g.setColour (glyph);
                    g.strokePath (hook, juce::PathStrokeType (1.8f, juce::PathStrokeType::curved,
                                                              juce::PathStrokeType::rounded));
                    juce::Path head;
                    head.addTriangle (cx - 8.4f, cy + 4.3f,
                                      cx - 1.3f, cy + 4.3f,
                                      cx - 1.3f, cy - 1.3f);
                    g.fillPath (head);
                }
            }
        }

        // 选区块：香槟琥珀半透明高亮 + 选区内波形提亮 + 精致圆胶囊把手
        if (selFirst >= 0 && selLast >= selFirst)
        {
            const auto sp = waveSelectionPixels();
            const int left  = sp.x0;
            const int right = sp.x1;
            auto selRect = juce::Rectangle<int> (sp.visL, body.getY(),
                                                 juce::jmax (0, sp.visR - sp.visL),
                                                 body.getHeight() - loopBarH);

            // 选区内先叠柔和香槟底纹，再把选中段波形高亮成香槟金
            g.setColour (Theme::amber.withAlpha (0.18f));
            g.fillRect (selRect);
            if (selRect.getWidth() > 0)
            {
                juce::Graphics::ScopedSaveState selWaveClip (g);
                g.reduceClipRegion (selRect);
                g.setColour (Theme::waveSelFill);
                thumbnail.drawChannels (g, body.reduced (2, 18), viewStart, viewEnd, 1.0f);
            }

            // 词边界细线
            g.setColour (Theme::textPrimary.withAlpha (0.14f));
            for (int i = selFirst; i <= selLast && i < (int) words.size(); ++i)
            {
                const int wx = (int) waveTimeToX (words[(size_t) i].start);
                if (wx >= selRect.getX() && wx <= selRect.getRight())
                    g.drawVerticalLine (wx, selRect.getY() + 18, selRect.getBottom() - 2);
            }

            // 两端香槟金边界线 + 精致双层圆把手
            g.setColour (Theme::amberBright);
            g.drawVerticalLine (left,  body.getY(), body.getBottom());
            g.drawVerticalLine (right, body.getY(), body.getBottom());
            for (int hx : { left, right })
            {
                g.setColour (Theme::canvas);
                g.fillEllipse ((float) hx - 6.5f, (float) body.getY() - 3.5f, 13.0f, 13.0f);
                g.setColour (Theme::textPrimary);
                g.fillEllipse ((float) hx - 5.0f, (float) body.getY() - 2.0f, 10.0f, 10.0f);
                g.setColour (Theme::amber);
                g.fillEllipse ((float) hx - 2.0f, (float) body.getY() + 1.0f, 4.0f, 4.0f);
            }

            // 试听按钮：香槟金圆按钮 + 柔和暗边
            const auto btn = selectionPlayButtonPos();
            const int mid = btn.x;
            const int cy  = btn.y;
            const int rad = selectionPlayButtonRadius();
            if (rad > 0)
            {
                const float k = (float) rad / 13.0f;
                g.setColour (Theme::canvas.withAlpha (0.65f));
                g.fillEllipse ((float) mid - (float) rad - 2.0f, (float) cy - (float) rad - 2.0f,
                               (float) (rad * 2) + 4.0f, (float) (rad * 2) + 4.0f);
                g.setColour (Theme::amber);
                g.fillEllipse ((float) mid - (float) rad, (float) cy - (float) rad,
                               (float) (rad * 2), (float) (rad * 2));
                g.setColour (Theme::amberText);
                if (playing.load())
                {
                    const float half = 5.0f * k;
                    g.fillRoundedRectangle ((float) mid - half, (float) cy - half, half * 2.0f, half * 2.0f, 1.5f);
                }
                else
                {
                    juce::Path p;
                    p.addTriangle ((float) mid - 4.0f * k, (float) cy - 7.0f * k,
                                   (float) mid + 7.0f * k, (float) cy,
                                   (float) mid - 4.0f * k, (float) cy + 7.0f * k);
                    g.fillPath (p);
                }
            }

            // 时间标签圆角徽章
            if (selRect.getWidth() > 0)
            {
                const auto label = juce::String (selStart, 1) + "s – " + juce::String (selEnd, 1) + "s";
                const auto labelFont = vmUiFont (11.0f, true);
                g.setFont (labelFont);
                const int tw = juce::GlyphArrangement::getStringWidthInt (labelFont, label) + 12;
                auto labelBox = juce::Rectangle<int> (juce::jmax (selRect.getX() + 4, body.getX() + 4),
                                                      selRect.getY() + 20, tw, 18);
                g.setColour (Theme::canvas.withAlpha (0.86f));
                g.fillRoundedRectangle (labelBox.toFloat(), 5.0f);
                g.setColour (Theme::amber.withAlpha (0.45f));
                g.drawRoundedRectangle (labelBox.toFloat().reduced (0.5f), 5.0f, 1.0f);
                g.setColour (Theme::amberBright);
                g.drawText (label, labelBox, juce::Justification::centred);
            }
        }

        // 播放位置指针（带顶部倒三角标头）
        auto drawPlayhead = [&] (int px)
        {
            if (px < body.getX() || px > body.getRight()) return;
            g.setColour (Theme::teal.withAlpha (0.22f));
            g.fillRect (px - 2, body.getY(), 5, body.getHeight());
            g.setColour (Theme::teal);
            g.drawVerticalLine (px, body.getY(), body.getBottom());
            juce::Path cap;
            cap.addTriangle ((float) px - 5.5f, (float) body.getY(),
                             (float) px + 5.5f, (float) body.getY(),
                             (float) px,        (float) body.getY() + 7.5f);
            g.fillPath (cap);
        };
        if (playing.load())
            drawPlayhead ((int) waveTimeToX (playheadSec));
        else if (caretWord >= 0 && caretWord < (int) words.size() && caretVisible)
            drawPlayhead ((int) waveTimeToX (playheadSec));

        // ---- 底部词条轨道 ----
        if (! words.empty())
        {
            const auto strip = waveArea.withTrimmedTop (body.getHeight());
            juce::Graphics::ScopedSaveState stripClip (g);
            g.reduceClipRegion (strip);

            g.setColour (Theme::panel.withAlpha (0.8f));
            g.fillRect (strip);
            g.setColour (Theme::hairline.withAlpha (0.7f));
            g.drawHorizontalLine (strip.getY(), (float) strip.getX() + 1.0f, (float) strip.getRight() - 1.0f);

            g.setFont (vmUiFont (13.5f));
            const int playingIdx = getPlayingWordIndex();

            for (const auto& cell : computeWaveWordStrip())
            {
                const int i = cell.wordIndex;
                auto r = strip.withX (cell.x).withWidth (cell.w);
                const auto rf = r.toFloat().reduced (1.5f, 3.0f);

                const bool selected    = isWordSelected (i);
                const bool playingWord = (i == playingIdx);

                if (playingWord)      g.setColour (Theme::teal);
                else if (selected)    g.setColour (Theme::amber);
                else                  g.setColour (Theme::surface);
                g.fillRoundedRectangle (rf, 5.0f);
                if (! playingWord && ! selected)
                {
                    g.setColour (Theme::hairline);
                    g.drawRoundedRectangle (rf, 5.0f, 1.0f);
                }

                g.setColour ((playingWord || selected) ? Theme::amberText : Theme::textSecondary);
                g.drawFittedText (words[(size_t) i].text, r, juce::Justification::centred, 1);
            }
        }

        // 视窗提示角标
        {
            auto hintBox = juce::Rectangle<int> (body.getX() + 6,
                                                 loopBarTop() - loopBarGrabAbove - 15,
                                                 body.getWidth() - 12, 14);
            g.setFont (vmUiFont (10.5f));
            g.setColour (Theme::textMuted);
            g.drawText (vLen < total - 0.01
                            ? juce::String::fromUTF8 ("已放大 · 滚轮缩放 / Shift+滚轮平移 / 双击恢复全览")
                            : juce::String::fromUTF8 ("滚轮放大 · Shift+滚轮平移 · 双击恢复全览"),
                        hintBox, juce::Justification::centredRight);
        }
    }
    else
    {
        g.setColour (Theme::textMuted);
        g.setFont (vmUiFont (15.5f));
        g.drawText (juce::String::fromUTF8("把音频文件拖进来，或点左上角「导入」开始"), waveArea, juce::Justification::centred);
    }

    // 波形卡片外描边最后画，确保圆角轮廓干净锐利
    g.setColour (Theme::hairline);
    g.drawRoundedRectangle (waveArea.toFloat().reduced (0.5f), 10.0f, 1.0f);
}

//==============================================================================
void MainComponent::resized()
{
    auto area = getLocalBounds();

    // 进度遮罩要始终铺满整窗（扫描中/识别中改窗口大小也不留边）
    if (scanOverlay != nullptr)  scanOverlay->setBounds (area);
    if (taskOverlay != nullptr)  taskOverlay->setBounds (area);

    toolbarArea = area.removeFromTop (56);
    auto toolbar = toolbarArea.reduced (14, 0);
    toolbar.removeFromTop (6);
    toolbar.removeFromBottom (8);
    // 左侧「导入 / 识别 / 打开 / 保存」，右侧「声卡 / 插件 / 导出」
    const int btnW = 60;
    importButton.setBounds (toolbar.removeFromLeft (btnW));  toolbar.removeFromLeft (6);
    loudnessButton.setBounds (toolbar.removeFromLeft (btnW)); toolbar.removeFromLeft (6);
    asrButton.setBounds      (toolbar.removeFromLeft (btnW));
    toolbar.removeFromLeft (6);
    openButton.setBounds (toolbar.removeFromLeft (btnW));  toolbar.removeFromLeft (6);
    saveButton.setBounds (toolbar.removeFromLeft (btnW));
    toolbar.removeFromLeft (10);
    exportButton.setBounds (toolbar.removeFromRight (btnW + 4));
    toolbar.removeFromRight (6);
    pluginsButton.setBounds (toolbar.removeFromRight (btnW));
    toolbar.removeFromRight (6);
    audioDeviceButton.setBounds (toolbar.removeFromRight (btnW));

    {
        // 播放/暂停两个图标按钮：状态栏水平正中，外包居中走带胶囊；状态栏文字截止在胶囊左侧，绝不叠字
        auto sb = area.removeFromBottom (34).reduced (14, 0);
        const int tbtnW = 88, tgap = 6, tbtnH = sb.getHeight() - 10, tbotMargin = 5;
        auto center = sb.withWidth (tbtnW * 2 + tgap)
                         .withHeight (tbtnH)
                         .withX (sb.getX() + (sb.getWidth() - (tbtnW * 2 + tgap)) / 2)
                         .withBottom (sb.getBottom() - tbotMargin);
        transportCapsuleArea = center.expanded (4, 3);
        statusLabel.setBounds (sb.withRight (juce::jmax (sb.getX() + 80, transportCapsuleArea.getX() - 12)));
        playAllButton.setBounds  (center.withWidth (tbtnW));
        pauseAllButton.setBounds (center.withX (center.getX() + tbtnW + tgap).withWidth (tbtnW));
        playAllButton.toFront (false);
        pauseAllButton.toFront (false);
    }

    // 波形横贯整个窗口底部
    const int waveH = juce::jlimit (220, 380, area.getHeight() * 5 / 12);
    waveArea = area.removeFromBottom (waveH).reduced (14, 6);

    // 缩放按钮：贴在波形区右上角（时间尺下方）
    {
        auto ctl = waveArea.reduced (8, 0).withTrimmedTop (22).removeFromTop (24).removeFromRight (150);
        zoomFitButton.setBounds  (ctl.removeFromRight (50)); ctl.removeFromRight (4);
        zoomInButton.setBounds   (ctl.removeFromRight (34)); ctl.removeFromRight (4);
        zoomOutButton.setBounds  (ctl.removeFromRight (34));
        const bool hasAudio = waveAudioLoaded();
        zoomOutButton.setVisible (hasAudio);
        zoomInButton.setVisible  (hasAudio);
        zoomFitButton.setVisible (hasAudio);
    }

    // 中部卡片行（左台词卡 + 右插件机架卡，中间留 10px 呼吸间距）
    auto midArea = area.reduced (14, 8);
    const int rackW = midArea.getWidth() >= 1360 ? 580 : 510;
    rightCardArea = midArea.removeFromRight (rackW);
    midArea.removeFromRight (10);
    leftCardArea  = midArea;

    // 右侧机架卡片内部排版
    auto right = rightCardArea.reduced (12, 6);
    {
        auto titleRow = right.removeFromTop (30);
        resetButton.setBounds (titleRow.removeFromRight (60).reduced (0, 3));
        pluginTitle.setBounds (titleRow);
    }
    right.removeFromTop (6);

    // 机架纵向按可用高度等比收缩
    const int rackH = right.getHeight();
    const double rackScale = juce::jmin (1.0, rackH / 680.0);
    const int actionH = juce::jmax (32, juce::roundToInt (42 * rackScale));
    const int sliderH = juce::jmax (54, juce::roundToInt (84 * rackScale));
    const int slotH   = juce::jmax (1, (rackH - actionH - sliderH) / 6);

    {
        const int insetY = juce::jlimit (1, 4, slotH / 12);
        const int bypassW = juce::jlimit (16, 26, slotH - 2 * insetY);
        for (int i = 0; i < 6; ++i)
        {
            auto row = right.removeFromTop (slotH).reduced (0, insetY);
            bypassButtons[i].setBounds (row.removeFromLeft (bypassW + 7).removeFromLeft (bypassW)
                                                    .withSizeKeepingCentre (bypassW, bypassW));
            slotButtons[i].setBounds (row);
        }
    }

    {
        const int rowH = sliderH / 2;
        const int sliderInsetY = juce::jlimit (2, 7, rowH / 5);
        auto gp = right.removeFromTop (sliderH);
        auto row1 = gp.removeFromTop (rowH).reduced (2, 0);
        levelLabel.setBounds (row1.removeFromLeft (96));
        levelSlider.setBounds (row1.reduced (0, sliderInsetY));
        auto row2 = gp.removeFromTop (rowH).reduced (2, 0);
        panLabel.setBounds (row2.removeFromLeft (96));
        panSlider.setBounds (row2.reduced (0, sliderInsetY));
    }

    {
        auto actionRow = right.removeFromTop (actionH).reduced (0, 2);
        const int gap = 10;
        const int btnW2 = (actionRow.getWidth() - gap) / 2;
        applyButton.setBounds (actionRow.withWidth (btnW2));
        removeButton.setBounds (actionRow.withX (actionRow.getX() + btnW2 + gap).withWidth (btnW2));
    }

    // 左侧台词卡片内部排版
    auto left = leftCardArea.reduced (10, 6);
    {
        auto titleRowFull = left.removeFromTop (30);
        const int searchW = 132;
        auto searchRect = titleRowFull.removeFromRight (searchW).reduced (0, 3);
        searchBox.setBounds (searchRect);
        listTitle.setBounds (titleRowFull.withTrimmedLeft (4).withRight (searchRect.getX() - 8));
    }
    left.removeFromTop (4);
    wordViewport.setBounds (left);
    refreshTranscript();

    // 插件选择器铺满主界面
    if (pluginChooser != nullptr) pluginChooser->setBounds (getLocalBounds());
}

void MainComponent::timerCallback()
{
    bool needWaveRepaint = false;
    bool needTextRepaint = false;

    if (playing.load() && playbackSource != nullptr)
    {
        playheadSec = playbackSource->getCurrentSec();

        const int idx = getPlayingWordIndex();
        if (idx >= 0 && idx != lastScrolledWord)
        {
            lastScrolledWord = idx;
            transcript.ensureWordVisible (idx);
        }

        needWaveRepaint = true;
        needTextRepaint = true;
        ensurePlayheadVisible();
    }
    else
    {
        lastScrolledWord = -1;

        // 光标闪烁（约 480ms 一亮一灭）；仅刷波形与台词局部区域，避免整窗重绘
        if (caretWord >= 0 && ++blinkTicks >= 4)
        {
            blinkTicks = 0;
            caretVisible = ! caretVisible;
            needWaveRepaint = true;
            needTextRepaint = true;
        }
    }

    if (needWaveRepaint) repaint (waveArea);
    if (needTextRepaint) transcript.repaint();
}

void MainComponent::changeListenerCallback (juce::ChangeBroadcaster* source)
{
    if (source != &thumbnail) return;

    ++waveThumbnailUpdates;

    // 缩略图后台扫描出新的波形块，立刻重绘波形区（只刷这一块，不动词表/机架）。
    // 这是「导入后立刻看到波形」的关键：之前没监听，要等识别引发的全窗口重绘才画出来。
    repaint (waveArea);

    // 缩略图是边扫边把总时长报上来的：视野边界还停在旧长度上时重新贴合一次
    const double total = thumbnail.getTotalLength();
    if (total > 0.0 && (viewEnd <= viewStart || viewEnd > total + 0.01))
    {
        fitWaveAll();
        repaint (waveArea);
    }
}

//==============================================================================
bool MainComponent::isInterestedInFileDrag (const juce::StringArray& files)
{
    return files.size() == 1 && juce::File (files[0]).existsAsFile();
}

void MainComponent::filesDropped (const juce::StringArray& files, int, int)
{
    if (files.size() == 1)
        importAudioFile (juce::File (files[0]));
}

//==============================================================================
// 波形视窗：时间 ↔ 屏幕 x 换算（只在视窗内线性映射）
double MainComponent::waveTimeToX (double t) const
{
    const auto body = waveBody();
    const double vLen = viewEnd - viewStart;
    if (vLen <= 0.0) return (double) body.getX();
    return body.getX() + (t - viewStart) / vLen * (double) body.getWidth();
}

double MainComponent::xToWaveTime (int x) const
{
    const auto body = waveBody();
    if (body.getWidth() <= 0) return viewStart;
    return viewStart + ((double) (x - body.getX()) / (double) body.getWidth()) * (viewEnd - viewStart);
}

void MainComponent::setWaveView (double s, double e)
{
    const double total = thumbnail.getTotalLength();
    if (total <= 0.0) { viewStart = viewEnd = 0.0; return; }

    // 最大放大：一屏 0.05 秒；素材本身比 0.05 秒还短时以总长为准，
    // 否则下限会大于上限，jlimit 的结果越界、波形只画在左边一小块
    const double minLen = juce::jmin (0.05, total);
    double len = juce::jlimit (minLen, total, e - s);
    s = juce::jlimit (0.0, juce::jmax (0.0, total - len), s);
    viewStart = s;
    viewEnd   = s + len;
    repaint();
}

// 缩放锚点：始终以当前选区中心为准（而不是鼠标位置）。
// 否则滚轮一放大视窗就往鼠标那边偏，选区跑到视野外，"又要找半天"。
// 没有选区时退回视窗中心，行为等价于"原地缩放"。
void MainComponent::zoomWaveCentred (double factor)
{
    double pivot = (viewStart + viewEnd) * 0.5;
    if (selFirst >= 0 && selLast >= selFirst)
        pivot = (selStart + selEnd) * 0.5;

    const double vLen = viewEnd - viewStart;
    const double newLen = vLen * factor;
    setWaveView (pivot - newLen * 0.5, pivot + newLen * 0.5);
}

void MainComponent::fitWaveAll()
{
    viewStart = 0.0;
    viewEnd   = thumbnail.getTotalLength();
    repaint();
}

// 选词后的视窗策略：保持稳定，只在“选区整段跑出当前视野”时才平移过去。
// 不再每次点词都把波形缩放贴合（那会让画面乱跳、把手贴着边缘没法拉）。
void MainComponent::fitViewToSelection()
{
    const double total = thumbnail.getTotalLength();
    if (total <= 0.0 || selFirst < 0 || selLast < selFirst) return;

    // 已经是全览：不动。
    if (viewEnd - viewStart >= total - 0.01) return;

    // 选区已完全在当前视野内：不动，避免点词时画面跳。
    if (selStart >= viewStart && selEnd <= viewEnd) return;

    // 选区有一部分在视野外：平移视野把它带进来，保持当前缩放（不缩放）。
    const double len = viewEnd - viewStart;
    double s = viewStart, e = viewEnd;
    if (selStart < viewStart) { s = selStart; e = s + len; }
    if (selEnd   > e)         { e = selEnd;   s = e - len; }
    setWaveView (s, e);
}

MainComponent::WaveSelectionPixels MainComponent::waveSelectionPixels() const
{
    WaveSelectionPixels out;
    const auto body = waveBody();
    const int x1 = (int) waveTimeToX (selStart);
    const int x2 = (int) waveTimeToX (selEnd);
    out.x0   = juce::jmin (x1, x2);
    out.x1   = juce::jmax (x1, x2, out.x0 + 10);
    out.visL = juce::jmax (out.x0, body.getX());
    out.visR = juce::jmin (out.x1, body.getRight());
    out.valid = (out.visR - out.visL > 0);
    return out;
}

juce::Point<int> MainComponent::selectionPlayButtonPos() const
{
    const auto body = waveBody();
    const auto sp = waveSelectionPixels();
    if (! sp.valid)
        return { body.getX() - 999, body.getCentreY() };

    const int r  = selectionPlayButtonRadius();
    const int lo = body.getX() + r + 2;
    const int hi = juce::jmax (lo, body.getRight() - r - 2);
    return { juce::jlimit (lo, hi, (sp.visL + sp.visR) / 2), body.getCentreY() };
}

int MainComponent::selectionPlayButtonRadius() const
{
    const auto sp = waveSelectionPixels();
    const int w = sp.visR - sp.visL;
    if (w < 14) return 0;
    return juce::jlimit (6, 13, w / 2 - 3);
}

// 播放时若指针跑出视窗，把视窗平移过去（保持缩放）
void MainComponent::ensurePlayheadVisible()
{
    if (viewEnd - viewStart >= thumbnail.getTotalLength() - 0.01) return; // 已是全览
    if (playheadSec >= viewStart && playheadSec <= viewEnd) return;
    const double len = viewEnd - viewStart;
    setWaveView (playheadSec - len * 0.3, playheadSec + len * 0.7);
}

std::vector<MainComponent::WaveWordLayoutItem> MainComponent::computeWaveWordStrip() const
{
    std::vector<WaveWordLayoutItem> out;
    if (thumbnail.getTotalLength() <= 0.0 || words.empty()) return out;

    const auto body  = waveBody();
    const auto strip = waveArea.withTrimmedTop (body.getHeight());
    const double vLen = juce::jmax (0.01, viewEnd - viewStart);
    const double minT = viewStart - vLen;
    const double maxT = viewEnd + vLen;

    // 二分定位视窗附近的首词，避免长音频下每次 paint/hit 从头扫全词表
    auto it = std::lower_bound (words.begin(), words.end(), minT,
                                [] (const Word& w, double t) { return w.end < t; });
    const auto wfFont = vmUiFont (14.0f);
    int prevRight = -100000000;

    for (size_t i = (size_t) std::distance (words.begin(), it); i < words.size(); ++i)
    {
        const auto& w = words[i];
        if (w.start > maxT) break;
        if (w.end < minT) continue;

        const int wx  = (int) waveTimeToX (w.start);
        const int wx2 = (int) waveTimeToX (w.end);
        int bw = juce::jmax (juce::jmax (14, wx2 - wx) + 6,
                             juce::GlyphArrangement::getStringWidthInt (wfFont, w.text) + 8);
        int bx = juce::jmax (wx, prevRight + 2);
        if (bx > body.getRight()) break;
        if (bx + bw < strip.getX()) { prevRight = bx + bw; continue; }
        if (bx < strip.getX())
        {
            bw -= (strip.getX() - bx);
            bx = strip.getX();
        }
        if (bx + bw > body.getRight()) bw = body.getRight() - bx;
        if (bw < 8) continue;
        prevRight = bx + bw;

        out.push_back ({ (int) i, bx, bw });
    }
    return out;
}

// 波形底部词条轨道：屏幕点 → 词下标（与 paint 共用 computeWaveWordStrip）
int MainComponent::wordAtWaveX (juce::Point<int> p) const
{
    const auto body = waveBody();
    const auto strip = waveArea.withTrimmedTop (body.getHeight());
    if (! strip.contains (p)) return -1;

    for (const auto& cell : computeWaveWordStrip())
        if (p.x >= cell.x && p.x <= cell.x + cell.w) return cell.wordIndex;
    return -1;
}

void MainComponent::mouseDown (const juce::MouseEvent& e)
{
    if (!waveArea.contains (e.getPosition()) || thumbnail.getTotalLength() <= 0.0)
        return;

    const auto body = waveBody();
    const auto sp = waveSelectionPixels();
    const int left  = sp.x0;
    const int right = sp.x1;
    const int x = e.x;

    // 0. 已应用段底部色条排在最前：点它 = 按该条记录的精确时间循环试听。
    //    为什么必须压过把手：把手的热区纵向铺满整个波形主体，而色条就贴在主体最底下那
    //    12px，先判把手会把「点色条」吃成「拉杆」——非但循环不起来，还顺手把选区时间
    //    改坏了（点完色条选区自己动了就是这个）。
    if (const int mi = momentAtLoopBar (e.getPosition()); mi >= 0)
    {
        if (loopingMoment == mi)          // 再点同一条 = 取消循环：紫色退回兰绿、去掉符号
        {
            stopPlayback();               // stopPlayback 不清武装态，这里显式撤销
            loopingMoment = -1;
            setStatus (juce::String::fromUTF8 ("已取消循环播放 · 空格或 ▶ 从指针处继续"));
        }
        else
        {
            playMomentLoop (mi);
        }
        grabKeyboardFocus();
        return;
    }

    // 1. 左右把手最优先（仅波形主体内且存在选区块时）：不得侵入底部词条行抢走点词。
    const int handleTol = juce::jlimit (5, 14, (right - left) / 4);
    if (selFirst >= 0 && e.y < body.getBottom() && std::abs (x - left)  < handleTol) { dragMode = DragMode::leftHandle;  return; }
    if (selFirst >= 0 && e.y < body.getBottom() && std::abs (x - right) < handleTol) { dragMode = DragMode::rightHandle; return; }

    // 2. 播放按钮：与绘制共用位置与半径，热区随按钮一起缩小
    const int btnRad = selFirst >= 0 ? selectionPlayButtonRadius() : 0;
    if (btnRad > 0
        && e.getPosition().getDistanceFrom (selectionPlayButtonPos()) < btnRad + 3)
    {
        if (playing.load()) stopPlayback(); else playSelection();
        return;
    }

    // 3. 底部词条轨道（仅限词条那一行）：点击 = 光标；拖动 = 选区（在 mouseDrag 里生成）
    if (const int wi = wordAtWaveX (e.getPosition()); wi >= 0)
    {
        dragMode = DragMode::waveWord;
        waveAnchorWord = wi;
        setCursorWord (wi);
        return;
    }

    // 4. 波形主体：按下 = 放播放指针（台词区光标同步到那一刻的词）；
    //    拖开 ≥5px 会在 mouseDrag 里升级成「拉选区」——在波形上直接框时间范围。
    dragMode = DragMode::playhead;
    grabKeyboardFocus();   // 点完直接能按空格从这里播
    setPlayheadAtTime (juce::jlimit (0.0, thumbnail.getTotalLength(), xToWaveTime (x)));
}

void MainComponent::mouseDrag (const juce::MouseEvent& e)
{
    if (dragMode == DragMode::none || thumbnail.getTotalLength() <= 0.0)
        return;

    // 拖动距离用事件自带的按下点算（不依赖鼠标源拖拽状态——自检合成的事件没有
    // 源状态，getDistanceFromDragStart() 恒为 0，会把所有合成拖动当成「没拖开」）。
    const double dragDist = e.getMouseDownPosition().toFloat().getDistanceFrom (e.position);

    // 词条轨道：轻微抖动（点击光标）不生成选区，拖开一点才算“拖动多选”
    if (dragMode == DragMode::waveWord && dragDist < 5.0)
        return;

    if (playing.load()) stopPlayback(); // 调选区时停止旧试听

    if (dragMode == DragMode::waveWord)
    {
        // 拖选中指针常会拖出词条那一行：把 y 钳回轨道中线再命中，保证拖选连贯
        const int stripY = waveBody().getBottom() + waveWordStripH / 2;
        if (const int wi = wordAtWaveX ({ e.x, stripY }); wi >= 0)
            selectWordRange (waveAnchorWord, wi);
        return;
    }

    // 主体按下是放指针；一旦拖开 ≥5px 就升级成拉选区（点击语义保持不变）。
    // 升级后指针留在按下处不动，选区两端跟着拖——和拉杆同一条精确时间链路。
    if (dragMode == DragMode::playhead && dragDist >= 5.0)
        dragMode = DragMode::bodyRange;

    const double total = thumbnail.getTotalLength();
    const double t = juce::jlimit (0.0, total, xToWaveTime (e.x));

    if (dragMode == DragMode::leftHandle)
    {
        const double maxStart = juce::jmax (0.0, selEnd - 0.01);
        selStart = juce::jlimit (0.0, maxStart, t);
    }
    else if (dragMode == DragMode::rightHandle)
    {
        const double minEnd = juce::jmin (total, selStart + 0.01);
        selEnd = juce::jlimit (minEnd, total, t);
    }
    else if (dragMode == DragMode::playhead)
        setPlayheadAtTime (t);   // 指针 + 台词区光标一起走
    else if (dragMode == DragMode::bodyRange)
    {
        // 锚点 = 按下那一刻的时间；拖过锚点到左侧时两端自动交换
        const double t0 = juce::jlimit (0.0, total,
                                        xToWaveTime (juce::roundToInt (e.getMouseDownPosition().getX())));
        selStart = juce::jmin (t0, t);
        selEnd   = juce::jmax (t0, t);
        if (selEnd - selStart < 0.01)
            selEnd = juce::jmin (total, selStart + 0.01);
    }

    if (dragMode == DragMode::leftHandle || dragMode == DragMode::rightHandle
        || dragMode == DragMode::bodyRange)
    {
        // 拉杆/拉选的时间是精确选区，词区间只作粗略对应；后续「应用」不得再用词边界覆盖。
        preciseSelection = true;
        updateWordRangeFromTime();   // 反推词区间 + 状态栏 + 台词区高亮一起刷新
    }

    repaint();
}

void MainComponent::mouseUp (const juce::MouseEvent&)
{
    const auto prev = dragMode;
    dragMode = DragMode::none;
    if (prev == DragMode::waveWord)
        commitWordSelection();
}

// 色条点得动（开始 / 取消循环），就得有个点得动的样子：悬停换手势光标。
void MainComponent::mouseMove (const juce::MouseEvent& e)
{
    setMouseCursor (momentAtLoopBar (e.getPosition()) >= 0
                        ? juce::MouseCursor::PointingHandCursor
                        : juce::MouseCursor::NormalCursor);
}

void MainComponent::mouseExit (const juce::MouseEvent&)
{
    setMouseCursor (juce::MouseCursor::NormalCursor);
}

// 滚轮：悬停处缩放；Shift+滚轮（或横向滚轮）平移
void MainComponent::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    if (!waveArea.contains (e.getPosition()) || thumbnail.getTotalLength() <= 0.0)
        return;

    const double total = thumbnail.getTotalLength();
    const double vLen = viewEnd - viewStart;

    if (e.mods.isShiftDown() || std::abs (wheel.deltaX) > std::abs (wheel.deltaY))
    {
        const double d = (wheel.deltaX != 0.0 ? wheel.deltaX : wheel.deltaY) * vLen * 0.6;
        if (d != 0.0) setWaveView (viewStart + d, viewEnd + d);
    }
    else if (wheel.deltaY != 0.0)
    {
        // 常规习惯：向上滚 = 放大（视窗变短），向下滚 = 缩小
        const double factor = wheel.deltaY > 0.0 ? 0.8 : 1.25;
        if (vLen * factor >= total - 0.01 && factor > 1.0) { fitWaveAll(); return; }
        zoomWaveCentred (factor);
    }
}

// 双击波形：恢复全览
void MainComponent::mouseDoubleClick (const juce::MouseEvent& e)
{
    if (waveArea.contains (e.getPosition()) && thumbnail.getTotalLength() > 0.0)
        fitWaveAll();
}

//==============================================================================
MainComponent::Word MainComponent::getWord (int index) const
{
    if (index < 0 || index >= (int) words.size()) return Word {};
    return words[(size_t) index];
}

bool MainComponent::isWordApplied (int index) const
{
    for (const auto& m : moments)
        if (m.applied && index >= m.firstWord && index <= m.lastWord) return true;
    return false;
}

bool MainComponent::isWordSelected (int index) const
{
    return selFirst >= 0 && index >= selFirst && index <= selLast;
}

juce::String MainComponent::getSearchText() const
{
    return searchBox.getText().trim();
}

//==============================================================================
// 搜索：把词表拼成一条「无标点、统一小写」的串，用它做子串匹配，命中区间换算回词下标。
// 这样既能搜单字、也能搜跨词短语，还不受原文标点与空格干扰。
void MainComponent::rebuildSearchFlat()
{
    searchFlat.clear();
    searchFlatToWord.clear();
    std::string utf8;
    utf8.reserve (words.size() * 4 + 16);
    searchFlatToWord.reserve (words.size() * 2);

    for (size_t i = 0; i < words.size(); ++i)
    {
        const auto text = words[i].text.toLowerCase();
        for (auto ptr = text.getCharPointer(); ! ptr.isEmpty(); ++ptr)
        {
            const auto ch = *ptr;
            if (juce::CharacterFunctions::isWhitespace (ch)) continue;
            char enc[8];
            juce::CharPointer_UTF8 dst (enc);
            dst.write (ch);
            utf8.append (enc, (size_t) (dst.getAddress() - enc));
            searchFlatToWord.push_back ((int) i);
        }
    }
    searchFlat = juce::String::fromUTF8 (utf8.data(), (int) utf8.size());

    searchResultsDirty = false;
    searchAppliedQuery.clear();   // 索引重建后必须重新扫描
}

void MainComponent::invalidateSearchIndex()
{
    searchResultsDirty = true;
    searchMatches.clear();
    activeMatch = -1;
    searchAppliedQuery.clear();
}

void MainComponent::scanSearchMatches (const juce::String& pattern)
{
    searchMatches.clear();
    activeMatch = -1;

    if (pattern.isEmpty() || searchFlat.isEmpty())
    {
        searchAppliedQuery = pattern;
        return;
    }

    const int patLen = pattern.length();
    int from = 0;

    for (;;)
    {
        const int pos = searchFlat.indexOfIgnoreCase (from, pattern);
        if (pos < 0) break;

        const int lastPos = juce::jmin (pos + patLen - 1, (int) searchFlatToWord.size() - 1);
        const int firstWord = searchFlatToWord[(size_t) pos];
        const int lastWord  = searchFlatToWord[(size_t) lastPos];

        if (firstWord >= 0 && lastWord >= firstWord)
            searchMatches.emplace_back (firstWord, lastWord);

        from = pos + juce::jmax (1, patLen);   // 不把同一处重复计入
    }

    searchAppliedQuery = pattern;
}

bool MainComponent::isWordSearchMatch (int index) const
{
    for (const auto& m : searchMatches)
        if (index >= m.first && index <= m.second) return true;
    return false;
}

void MainComponent::gotoSearchMatch (int matchIndex)
{
    if (searchMatches.empty()) return;

    activeMatch = juce::jlimit (0, (int) searchMatches.size() - 1, matchIndex);

    const auto& m = searchMatches[(size_t) activeMatch];

    // 光标 + 播放指针同步到该命中的首词（setCursorWord 内部会停播、滚动进可视区）
    setCursorWord (m.first);

    setStatus (juce::String::fromUTF8 ("搜索：第 ") + juce::String (activeMatch + 1)
               + "/" + juce::String ((int) searchMatches.size())
               + juce::String::fromUTF8 (" 处命中「") + searchAppliedQuery
               + juce::String::fromUTF8 ("」 · 共匹配 ") + juce::String ((int) searchMatches.size())
               + juce::String::fromUTF8 (" 处 · Enter 下一处，Shift+Enter 上一处"));
}

void MainComponent::applySearch (bool jumpToFirst)
{
    const auto raw = getSearchText().toLowerCase();
    std::string patUtf8;
    patUtf8.reserve ((size_t) raw.getNumBytesAsUTF8() + 4);
    for (auto ptr = raw.getCharPointer(); ! ptr.isEmpty(); ++ptr)
    {
        const auto ch = *ptr;
        if (juce::CharacterFunctions::isWhitespace (ch)) continue;
        char enc[8];
        juce::CharPointer_UTF8 dst (enc);
        dst.write (ch);
        patUtf8.append (enc, (size_t) (dst.getAddress() - enc));
    }
    const juce::String pattern = juce::String::fromUTF8 (patUtf8.data(), (int) patUtf8.size());

    if (pattern.isEmpty())
    {
        searchMatches.clear();
        activeMatch = -1;
        searchAppliedQuery.clear();
        transcript.repaint();
        return;
    }

    if (searchResultsDirty) rebuildSearchFlat();

    if (pattern != searchAppliedQuery)
    {
        scanSearchMatches (pattern);
        if (jumpToFirst && ! searchMatches.empty())
        {
            gotoSearchMatch (0);
            return;
        }
    }
    else if (jumpToFirst && ! searchMatches.empty())
    {
        gotoSearchMatch (0);
        return;
    }

    if (activeMatch >= (int) searchMatches.size()) activeMatch = -1;
    transcript.repaint();
}

void MainComponent::stepSearchMatch (int dir)
{
    applySearch (false);   // 输入框内容可能已经变了，先对齐命中表

    if (searchMatches.empty())
    {
        const auto pattern = getSearchText().toLowerCase().trim();
        if (! pattern.isEmpty())
            setStatus (juce::String::fromUTF8 ("搜索「") + pattern
                       + juce::String::fromUTF8 ("」：没有命中"));
        return;
    }

    if (activeMatch < 0)
    {
        gotoSearchMatch (dir >= 0 ? 0 : (int) searchMatches.size() - 1);
        return;
    }

    const int n = (int) searchMatches.size();
    gotoSearchMatch (((activeMatch + dir) % n + n) % n);
}

void MainComponent::setCursorWord (int index)
{
    if (index < 0 || index >= (int) words.size()) return;
    if (playing.load()) stopPlayback();

    // 点击 = 光标：清掉旧的拖选选区，只把播放指针放到该词起点。
    // 选区块只能由拖动产生（mouseDrag → selectWordRange）。
    selFirst = selLast = -1;
    preciseSelection = false;
    caretWord = index;
    caretVisible = true;
    blinkTicks = 0;

    playheadSec = words[(size_t) index].start;
    ensurePlayheadVisible();
    transcript.ensureWordVisible (index);

    // 单击词本身不产生选区；但这个词落在已应用段里时，下面会把那一段的插件链、
    // 电平/声像连同选区一起读回（改效果不用再拖一遍范围）。
    const juce::String appliedInfo = restoreAppliedChainAtCaret (index);
    setStatus (juce::String::fromUTF8 ("光标定位「") + words[(size_t) index].text
               + juce::String::fromUTF8 ("」 ") + juce::String (words[(size_t) index].start, 1)
               + "s · " + juce::String::fromUTF8 ("空格/播放键从这里播")
               + (appliedInfo.isNotEmpty() ? juce::String::fromUTF8 (" · ") + appliedInfo
                                           : juce::String()));
    transcript.repaint();
    repaint();
}

// 时刻 → 词下标（二分查找，O(log N)）：落在词内返回该词，落在词间空隙归给前一个词
int MainComponent::wordIndexAtTime (double t) const
{
    if (words.empty()) return -1;

    // 找首个 start > t 的词，它的前一个词（若存在）就是最可能包含 t 或紧邻 t 之前的词
    auto it = std::upper_bound (words.begin(), words.end(), t,
                                [] (double val, const Word& w) { return val < w.start; });
    if (it == words.begin())
        return (t >= words[0].start && t <= words[0].end) ? 0 : -1;

    const int prevIdx = (int) std::distance (words.begin(), it) - 1;
    // 若存在轻度时间重叠，先在紧邻窗口内优先命中精确包含 t 的词
    for (int i = prevIdx; i >= juce::jmax (0, prevIdx - 4); --i)
        if (t >= words[(size_t) i].start && t <= words[(size_t) i].end)
            return i;
    return prevIdx;
}

// 波形上点/拖出来的播放指针：时间不吸附到词（想停哪儿停哪儿），但上面识别词区的
// 闪烁光标要跟着落到这一时刻所在的词，并把那一行滚进可视区 —— 下面动了上面也必须动。
void MainComponent::setPlayheadAtTime (double seconds)
{
    const double total = audioBuffer != nullptr && sampleRate > 0.0
                           ? (double) audioBuffer->getNumSamples() / sampleRate
                           : thumbnail.getTotalLength();
    seconds = juce::jlimit (0.0, total, seconds);

    if (playing.load()) stopPlayback();   // 挪指针 = 先停下正在播的旧试听

    playheadSec = seconds;
    ensurePlayheadVisible();

    selFirst = selLast = -1;
    preciseSelection = false;
    selStart = selEnd = 0.0;

    const int idx = wordIndexAtTime (seconds);
    caretWord = idx;
    caretVisible = true;
    blinkTicks = 0;
    if (idx >= 0) transcript.ensureWordVisible (idx);

    // 波形上点回放指针也属于「回到那一段」：同样把已应用的插件与参数显示回来。
    const juce::String appliedInfo = idx >= 0 ? restoreAppliedChainAtCaret (idx)
                                              : (invalidateChainLink(), juce::String());
    setStatus (juce::String::fromUTF8 ("播放指针 ") + juce::String (playheadSec, 1) + "s"
               + (idx >= 0 ? juce::String::fromUTF8 (" · 「") + words[(size_t) idx].text
                             + juce::String::fromUTF8 ("」")
                           : juce::String())
               + juce::String::fromUTF8 (" · 空格 / 播放键从这里播")
               + (appliedInfo.isNotEmpty() ? juce::String::fromUTF8 (" · ") + appliedInfo
                                           : juce::String()));

    transcript.repaint();
    repaint();
}

void MainComponent::movePlayheadToSelection()
{
    if (selFirst < 0 || selFirst >= (int) words.size()) return;
    if (playing.load()) stopPlayback();   // 选词 = 停下并把指针放到词头，空格/播放键从这里继续
    playheadSec = words[(size_t) selFirst].start;
    ensurePlayheadVisible();
    repaint();
}

void MainComponent::selectSingleWord (int index)
{
    if (index < 0 || index >= (int) words.size()) return;
    caretWord = -1;                    // 产生选区时清掉点击光标
    preciseSelection = false;          // 重新选词：时间回到该词的精确边界
    selFirst = selLast = index;
    selectionToMoment();
    fitViewToSelection();
    movePlayheadToSelection();
    setStatus (juce::String::fromUTF8("已选 1 词 · ")
               + juce::String (words[(size_t) selFirst].start, 1) + "s – "
               + juce::String (words[(size_t) selFirst].end, 1) + "s");
    transcript.repaint();
}

void MainComponent::extendWordSelection (int index)
{
    if (index < 0 || index >= (int) words.size() || selFirst < 0) return;
    caretWord = -1;
    preciseSelection = false;
    selFirst = juce::jmin (selFirst, index);
    selLast  = juce::jmax (selLast, index);
    selectionToMoment();
    fitViewToSelection();
    movePlayheadToSelection();
    setStatus (juce::String::fromUTF8("已选 ") + juce::String (selLast - selFirst + 1)
               + juce::String::fromUTF8(" 词 · ")
               + juce::String (words[(size_t) selFirst].start, 1) + "s – "
               + juce::String (words[(size_t) selLast].end, 1) + "s");
    transcript.repaint();
}

// 拖动中：以按下点为锚点算区间。锚点法可以往回拖缩小选区，
// 也不会像「取并集」那样一旦拖过界就再也收不回来。
// 拖动期间不回载插件链与电平（那会在每次移动时 setState / 停掉试听），松开时由
// commitWordSelection() 统一做一次。
void MainComponent::selectWordRange (int a, int b)
{
    if (a < 0 || b < 0 || a >= (int) words.size() || b >= (int) words.size()) return;
    if (a > b) std::swap (a, b);
    if (a == selFirst && b == selLast && ! preciseSelection && caretWord < 0) return;
    caretWord = -1;
    preciseSelection = false;

    selFirst = a;
    selLast  = b;
    selectionToMoment (false);
    fitViewToSelection();
    movePlayheadToSelection();
    setStatus (juce::String::fromUTF8("已选 ") + juce::String (selLast - selFirst + 1)
               + juce::String::fromUTF8(" 词 · ")
               + juce::String (words[(size_t) selFirst].start, 1) + "s – "
               + juce::String (words[(size_t) selLast].end, 1) + "s");
    transcript.repaint();
}

void MainComponent::commitWordSelection()
{
    if (selFirst < 0) return;
    selectionToMoment (true);
}

// 要编辑的范围：命中词若已在一串多选里，就编辑整段（拖选一段 → 右键 → 改的就是这几个词）；
// 否则只编辑这一个词。抽成纯函数便于自检直接核对，不必弹出模态框。
// 词上右键菜单的全部内容：只有「编辑」一项。菜单单独抽出来，自检可以数条目，
// 防止哪天又把这些重复项加回来。
void MainComponent::fillWordMenu (juce::PopupMenu& menu, int wordCount)
{
    menu.addItem (1, wordCount > 1 ? juce::String::fromUTF8("编辑这 ") + juce::String (wordCount)
                                     + juce::String::fromUTF8(" 个词…")
                                   : juce::String::fromUTF8("编辑…"));
}

void MainComponent::wordEditRange (int wordIndex, int& first, int& last) const
{
    first = last = -1;
    if (wordIndex < 0 || wordIndex >= (int) words.size()) return;

    first = last = wordIndex;
    if (selFirst >= 0 && selLast > selFirst
        && wordIndex >= selFirst && wordIndex <= selLast)
    {
        first = selFirst;
        last  = selLast;
    }
}

void MainComponent::showWordMenu (int wordIndex, juce::Point<int> screenPos)
{
    if (wordIndex < 0 || wordIndex >= (int) words.size()) return;

    // 菜单只留「编辑」：移除效果链在工具栏上有按钮（removeButton），词上再放一遍纯属
    // 重复；「选中全部同字」按需求去掉（selectAllSameWord 逻辑保留，需要时再挂回来）。
    int editFirst = wordIndex, editLast = wordIndex;
    wordEditRange (wordIndex, editFirst, editLast);
    const int count = editLast - editFirst + 1;

    juce::PopupMenu menu;
    themeMenu (menu);
    fillWordMenu (menu, count);

    juce::Component::SafePointer<MainComponent> safeThis (this);
    const int idx = wordIndex;
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea (
                            juce::Rectangle<int> (screenPos.x, screenPos.y, 1, 1)),
                        [safeThis, idx] (int result)
                        {
                            if (safeThis == nullptr || result == 0) return;
                            safeThis->showWordEditBox (idx);
                        });
}

void MainComponent::showWordEditBox (int wordIndex)
{
    if (wordIndex < 0 || wordIndex >= (int) words.size()) return;

    // 双击 / 右键时若这个词已经在一串多选里，就编辑整段选区；否则只编辑这一个词
    int first = wordIndex, last = wordIndex;
    wordEditRange (wordIndex, first, last);
    const int count = last - first + 1;

    juce::String joined;
    for (int i = first; i <= last; ++i)
        joined += (i > first ? " " : "") + words[(size_t) i].text;

    auto* aw = new juce::AlertWindow (count > 1 ? juce::String::fromUTF8("编辑 ") + juce::String (count)
                                                  + juce::String::fromUTF8(" 个词")
                                                : juce::String::fromUTF8("编辑"),
                                      juce::String(),
                                      juce::MessageBoxIconType::NoIcon,
                                      this);
    aw->addTextEditor ("text", joined, {});
    aw->addButton (juce::String::fromUTF8("确定"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton (juce::String::fromUTF8("取消"), 0, juce::KeyPress (juce::KeyPress::escapeKey));
    vmStyleAlertWindow (*aw);

    if (auto* te = aw->getTextEditor ("text"))
        te->selectAll();

    juce::Component::SafePointer<MainComponent> safeThis (this);
    aw->enterModalState (true, juce::ModalCallbackFunction::create (
        [safeThis, aw, first, last] (int result)
        {
            if (result != 1 || safeThis == nullptr) return;
            if (first < 0 || last >= (int) safeThis->words.size()) return;

            const auto text = aw->getTextEditorContents ("text").trim();
            if (text.isEmpty()) return;

            safeThis->applyWordEdit (first, last, text);
        }), true);

    aw->setVisible (true);
}

// 改词（单字直接替换；多词则按空格 / 逐字重新分词并重分配时间戳）。
// 从对话框回调里抽出来，便于自动化自检直接调用同一套逻辑。
void MainComponent::applyWordEdit (int first, int last, const juce::String& text)
{
    if (first < 0 || last < first || last >= (int) words.size()) return;
    if (text.isEmpty()) return;

    if (first == last)
    {
        words[(size_t) first].text = text;
        invalidateSearchIndex();   // 词面变了：旧命中下标不再可信（多词分支同样要调）
    }
    else
    {
        // 多词编辑：按空格分词；没空格就逐字拆。新词表整段替换旧选区，
        // 时间戳在 [首词起点, 尾词终点] 内按字数比例重新分配。
        auto toks = juce::StringArray::fromTokens (text, true);
        toks.removeEmptyStrings (true);
        if (toks.size() <= 1 && text.length() > 1)
        {
            // 没有空格：整串逐字拆开。必须先清空——否则会把整串和每个字都算进去，
            // 词数凭空翻倍（原写法正是此处漏了 clear）
            toks.clear();
            for (auto ptr = text.getCharPointer(); ! ptr.isEmpty(); ++ptr)
                toks.add (juce::String::charToString (*ptr));
        }
        if (toks.isEmpty()) return;

        const double t0 = words[(size_t) first].start;
        const double t1 = words[(size_t) last].end;

        int totalChars = 0;
        for (const auto& t : toks) totalChars += juce::jmax (1, t.length());
        const double span  = juce::jmax (0.01, t1 - t0);

        std::vector<Word> newWords;
        double cur = t0;
        for (const auto& t : toks)
        {
            const double dur = span * juce::jmax (1, t.length()) / (double) totalChars;
            newWords.push_back (Word { t, cur, cur + dur });
            cur += dur;
        }

        const int oldCount = last - first + 1;
        const int delta    = (int) newWords.size() - oldCount;

        // erase 在 first==0 时会使原 begin() 迭代器失效，insert 必须重新取 words.begin()
        words.erase (words.begin() + first, words.begin() + last + 1);
        words.insert (words.begin() + first, newWords.begin(), newWords.end());
        invalidateSearchIndex();   // 词表变了，旧命中下标不再可信

        // 标点随词表一起迁移：词数不变时索引天然对齐，逐位保留即可；
        // 词数变了就把旧区间的标点并到新末词上。若留在原地不动，后面每个词
        // 的标点都会错一位（表现为整段标点全挂到错词后面）。
        if (delta != 0 && first <= (int) wordPunct.size())
        {
            const int oldEnd = juce::jmin (last + 1, (int) wordPunct.size());
            juce::String merged;
            for (int i = first; i < oldEnd; ++i) merged += wordPunct[(size_t) i];

            wordPunct.erase (wordPunct.begin() + first, wordPunct.begin() + oldEnd);
            wordPunct.insert (wordPunct.begin() + first, newWords.size(), juce::String());
            if (merged.isNotEmpty() && ! newWords.empty())
                wordPunct[(size_t) (first + (int) newWords.size() - 1)] = merged;
        }

        // 已应用段落：改动之后的整体平移索引；与改动区间重叠的段落索引已失效，
        // 按时间范围在新词表上重新定位（音频没变，时间轴可信）。
        auto remapRange = [this] (int& f, int& l, double s, double e)
        {
            int nf = -1, nl = -1;
            for (int i = 0; i < (int) words.size(); ++i)
            {
                const auto& w = words[(size_t) i];
                if (w.end <= s + 0.001) continue;
                if (w.start >= e - 0.001) break;
                if (nf < 0) nf = i;
                nl = i;
            }
            if (nf >= 0) { f = nf; l = nl; }
            else if (! words.empty())
            {
                const int maxIdx = (int) words.size() - 1;
                f = juce::jlimit (0, maxIdx, f);
                l = juce::jlimit (f, maxIdx, l);
            }
        };

        const int maxWordIdx = juce::jmax (0, (int) words.size() - 1);
        for (auto& m : moments)
        {
            if (m.end <= t0 + 0.001) continue;                          // 完全在前：索引不变
            if (m.start >= t1 - 0.001 && m.firstWord > last)
            {
                m.firstWord = juce::jlimit (0, maxWordIdx, m.firstWord + delta);
                m.lastWord  = juce::jlimit (m.firstWord, maxWordIdx, m.lastWord + delta);
                continue;
            }
            remapRange (m.firstWord, m.lastWord, m.start, m.end);       // 与改动重叠
        }

        // 词表变了：机架与“哪一段”的对应关系不再可信，下一段重新回载
        invalidateChainLink();

        selFirst = first;
        selLast  = first + (int) newWords.size() - 1;
        preciseSelection = false;
        selStart = words[(size_t) selFirst].start;
        selEnd   = words[(size_t) selLast].end;

        // 光标下标同样要跟着词数变化平移：不然改完词紧接着按「清除」，
        // 会用旧下标去找段，删错或删不掉。
        if (caretWord > last)        caretWord += delta;
        else if (caretWord >= first) caretWord  = first;
        rebuildPhrases (true);   // 沿用迁移过的标点，不再用旧全文对位
    }

    // 兜底：标点数组与词表必须等长，否则绘制时整体错位
    if (wordPunct.size() != words.size())
        wordPunct.resize (words.size());

    refreshTranscript();
    transcript.repaint();
    repaint();
    setStatus (juce::String::fromUTF8("已改成「") + text + juce::String::fromUTF8("」"));
}

void MainComponent::rebuildPhrases (bool keepPunct)
{
    phrases.clear();
    if (words.empty()) { wordPunct.clear(); return; }

    const juce::String endChars = juce::String::fromUTF8 ("。！？!?;；");
    bool matched = false;
    std::vector<bool> cut (words.size(), false);   // cut[i] = 第 i 词后面断句

    bool reusedPunct = false;
    if (keepPunct && wordPunct.size() == words.size())
    {
        bool any = false;
        for (size_t i = 0; i < words.size(); ++i)
        {
            const auto& p = wordPunct[i];
            if (p.isEmpty()) continue;
            any = true;
            if (endChars.containsChar (p[p.length() - 1])) cut[i] = true;
        }
        if (any) { matched = true; reusedPunct = true; }
    }

    if (! reusedPunct)
    {
    wordPunct.assign (words.size(), {});

    if (transcriptText.isNotEmpty())
    {
        const juce::String punctChars = juce::String::fromUTF8 (
            "，。！？、；：…—·,!?;:~.（）()《》【】\u201c\u201d\u2018\u2019-");

        // 全局 LCS 对齐（词表拼接串 vs 全文），而非逐词向后 find：
        // 逐词 find 一旦尾段词序/内容与全文有出入（叠字、增删字），指针推进过快就卡死，
        // 后半段整段失配（实测 1030 词 894 起连续 120+ 词没标点）。LCS 全局最优，
        // 个别词不一致只影响它自己。Python difflib 预验证：后半段标点 3 → 26 处。
        // DP 只算对角带（两串同源、顺序一致），长文本内存/耗时都可控。
        // 先线性物化为定长 codepoint 数组：JUCE 9 的 String::operator[] 为 O(n) UTF-8 遍历，
        // 若在 DP 嵌套循环中反复按索引访问，数千字台词会退化为 O(band * N^2) 致主线程卡死。
        std::vector<juce::juce_wchar> jChars;
        std::vector<int> wordEnd;   // 每个词在 jChars 中的结束偏移（不含）
        wordEnd.reserve (words.size());
        for (const auto& w : words)
        {
            for (auto p = w.text.getCharPointer(); ! p.isEmpty(); ++p)
                jChars.push_back (*p);
            wordEnd.push_back ((int) jChars.size());
        }

        std::vector<juce::juce_wchar> tChars;
        for (auto p = transcriptText.getCharPointer(); ! p.isEmpty(); ++p)
            tChars.push_back (*p);

        const int NJ = (int) jChars.size();
        const int NT = (int) tChars.size();
        int hits = 0;

        const int band = juce::jmax (800, std::abs (NJ - NT) + 400);
        const long long cells = (long long) (NJ + 1) * (2 * band + 3);

        if (NJ > 0 && NT > 0 && NJ < 65000 && NT < 65000 && cells < 160000000LL)
        {
            // dp[i][d] = LCS(jChars[i..], tChars[j..])，j = i + d，|d| <= band+1
            const int W = 2 * band + 3;                       // 列：d + band + 1
            std::vector<uint16_t> dp (static_cast<size_t> (NJ + 1) * static_cast<size_t> (W), 0);
            auto at = [W, band] (int i, int d) -> size_t
            { return static_cast<size_t> (i) * static_cast<size_t> (W) + static_cast<size_t> (d + band + 1); };

            for (int i = NJ - 1; i >= 0; --i)
            {
                const juce::juce_wchar cj = jChars[(size_t) i];
                for (int d = band; d >= -band; --d)          // d+1 先算（同行依赖）
                {
                    const int j = i + d;
                    if (j < 0 || j >= NT) continue;
                    dp[at (i, d)] = (cj == tChars[(size_t) j])
                        ? static_cast<uint16_t> (dp[at (i + 1, d)] + 1)
                        : static_cast<uint16_t> (juce::jmax (dp[at (i + 1, d - 1)], dp[at (i, d + 1)]));
                }
            }

            // traceback：jChars 字符 → tChars 字符（-1 表示未匹配）
            std::vector<int> midx (static_cast<size_t> (NJ), -1);
            for (int i = 0, d = 0; i < NJ && std::abs (d) <= band;)
            {
                const int j = i + d;
                if (j < 0)               { ++d; continue; }
                if (j >= NT)             { ++i; --d; continue; }
                if (jChars[(size_t) i] == tChars[(size_t) j]) { midx[static_cast<size_t> (i)] = j; ++i; }
                else if (dp[at (i + 1, d - 1)] >= dp[at (i, d + 1)]) { ++i; --d; }
                else { ++d; }
            }

            for (size_t i = 0; i < words.size(); ++i)
            {
                if (words[i].text.isEmpty()) continue;
                const int wordStart = (i > 0) ? wordEnd[i - 1] : 0;
                int li = wordEnd[i] - 1;                    // 仅在本词 [wordStart, wordEnd[i]) 内找匹配字符
                while (li >= wordStart && midx[static_cast<size_t> (li)] < 0) --li;
                if (li < wordStart) continue;               // 本词无匹配字符，不得越界回溯到前一词重复抄标点
                ++hits;

                // 从该字符在全文中的位置向后读标点串
                int tj = midx[static_cast<size_t> (li)];
                juce::String punct;
                while (tj + 1 < NT)
                {
                    const juce::juce_wchar c = tChars[(size_t) (tj + 1)];
                    if (juce::CharacterFunctions::isWhitespace (c)) { ++tj; continue; }
                    if (punctChars.containsChar (c)) { punct += juce::String::charToString (c); ++tj; continue; }
                    break;
                }
                if (punct.isNotEmpty())
                {
                    wordPunct[i] = punct;
                    if (endChars.containsChar (punct[punct.length() - 1]))
                        cut[i] = true;
                }
            }
        }
        // 命中的词太少（全文和词表根本不是同一份内容）才整体退回停顿分句
        matched = (hits * 3 >= (int) words.size());
        if (! matched)
            wordPunct.assign (words.size(), {});
    }
    }   // if (! reusedPunct)

    // 兜底：标点数组必须与词表等长，否则绘制时会整体错位
    if (wordPunct.size() != words.size())
        wordPunct.resize (words.size());

    Phrase cur;
    cur.first = cur.last = 0;

    for (size_t i = 1; i < words.size(); ++i)
    {
        const bool boundary = matched
                            ? cut[i - 1]
                            : ((words[i].start - words[i - 1].end) > 0.65
                               || (cur.last - cur.first + 1) >= 14);
        if (boundary)
        {
            phrases.push_back (cur);
            cur.first = cur.last = (int) i;
        }
        else
        {
            cur.last = (int) i;
        }
    }
    phrases.push_back (cur);
}

//==============================================================================
// 台词连续排版：词块按面板宽度自然换行（每词只测一次字宽，paint 按可视区裁剪）
MainComponent::TranscriptPane::TranscriptPane (MainComponent& ownerIn)
    : owner (ownerIn)
{
    setOpaque (true);
}

int MainComponent::TranscriptPane::layoutAtWidth (int width)
{
    items.clear();
    punctItems.clear();
    if (width <= 0) return 0;

    items.reserve (owner.words.size());
    punctItems.reserve (owner.words.size() / 4 + 8);

    const int padX      = 22;
    const int padTop    = 10;
    const int lineH     = 40;
    const int gap       = 2;
    const int phraseGap = 10;
    const int padWord   = 2;
    const int rowGap    = 8;

    const auto wordFont = vmUiFont (19.0f);
    const int nWords = (int) owner.words.size();

    // 每词只量一次字宽与标点宽（避免循环内重复 GlyphArrangement 整形 3-4 次）
    std::vector<int> cWidths ((size_t) nWords, 0);
    std::vector<int> pWidths ((size_t) nWords, 0);
    for (int i = 0; i < nWords; ++i)
    {
        cWidths[(size_t) i] = juce::GlyphArrangement::getStringWidthInt (wordFont, owner.words[(size_t) i].text) + padWord * 2;
        if (i < (int) owner.wordPunct.size() && owner.wordPunct[(size_t) i].isNotEmpty())
            pWidths[(size_t) i] = juce::GlyphArrangement::getStringWidthInt (wordFont, owner.wordPunct[(size_t) i]) + 2;
    }

    const int textRight = width - padX;

    int  x    = padX;
    int  y    = padTop;
    int  line = 0;
    bool firstPhrase = true;

    for (const auto& ph : owner.phrases)
    {
        if (ph.first < 0 || ph.last < ph.first || ph.first >= nWords) continue;
        const int lastIdx = juce::jmin (ph.last, nWords - 1);

        if (! firstPhrase)
        {
            if (x + phraseGap + cWidths[(size_t) ph.first] + pWidths[(size_t) ph.first] > textRight && x > padX)
            {
                x = padX;
                y += lineH + rowGap;
                ++line;
            }
            else
            {
                x += phraseGap;
            }
        }
        firstPhrase = false;

        for (int i = ph.first; i <= lastIdx; ++i)
        {
            const int cw = cWidths[(size_t) i];
            const int pw = pWidths[(size_t) i];
            if (x + cw + pw > textRight && x > padX)
            {
                x = padX;
                y += lineH + rowGap;
                ++line;
            }

            Item it;
            it.r = juce::Rectangle<int> (x, y, cw, lineH);
            it.word = i;
            it.line = line;
            items.push_back (it);
            x += cw;

            if (pw > 0)
            {
                Item pt;
                pt.r = juce::Rectangle<int> (x, y, pw, lineH);
                pt.word = -1;
                pt.line = line;
                pt.label = owner.wordPunct[(size_t) i];
                punctItems.push_back (pt);
                x += pw;
            }
            x += gap;
        }
    }

    return y + lineH + padTop;
}

void MainComponent::TranscriptPane::paint (juce::Graphics& g)
{
    g.fillAll (Theme::panel);
    if (items.empty()) return;

    const auto clip = g.getClipBounds();
    const int clipTop = clip.getY() - 8;
    const int clipBot = clip.getBottom() + 8;

    // 二分定位可视区首尾词下标（items 按 y 单调非降），大篇幅台词只绘制视口内可见行
    auto firstVis = std::lower_bound (items.begin(), items.end(), clipTop,
                                      [] (const Item& it, int y) { return it.r.getBottom() < y; });
    auto lastVis  = std::upper_bound (firstVis, items.end(), clipBot,
                                      [] (int y, const Item& it) { return y < it.r.getY(); });
    const size_t visBegin = (size_t) std::distance (items.begin(), firstVis);
    const size_t visEnd   = (size_t) std::distance (items.begin(), lastVis);
    if (visBegin >= visEnd) return;

    // 扩展到整行起止，避免行内连续底纹在左右边界被截断
    size_t rowBegin = visBegin;
    while (rowBegin > 0 && items[rowBegin - 1].line == items[visBegin].line) --rowBegin;
    size_t rowEnd = visEnd;
    while (rowEnd < items.size() && items[rowEnd].line == items[visEnd - 1].line) ++rowEnd;

    const int playingIdx = owner.getPlayingWordIndex();
    const auto wordFont = vmUiFont (19.0f);

    // 预计算可见词的 3 个状态标记（每词只查一次，不再在底纹+文字两趟里重复线性扫描）
    const size_t visCount = rowEnd - rowBegin;
    std::vector<uint8_t> flags (visCount, 0);   // bit0=sel, bit1=applied, bit2=searchMatch
    const bool hasSearch = owner.getSearchMatchCount() > 0;
    for (size_t idx = 0; idx < visCount; ++idx)
    {
        const int w = items[rowBegin + idx].word;
        uint8_t f = 0;
        if (owner.isWordSelected (w))                    f |= 1;
        if (owner.isWordApplied (w))                     f |= 2;
        if (hasSearch && owner.isWordSearchMatch (w))    f |= 4;
        flags[idx] = f;
    }

    // ---- 0. 搜索命中底纹 ----
    if (hasSearch)
    {
        g.setColour (Theme::amber.withAlpha (0.22f));
        for (size_t i = rowBegin; i < rowEnd;)
        {
            const int line = items[i].line;
            size_t j = i;
            while (j < rowEnd && items[j].line == line) ++j;

            for (size_t k = i; k < j;)
            {
                if ((flags[k - rowBegin] & 4) != 0)
                {
                    size_t m = k + 1;
                    while (m < j && (flags[m - rowBegin] & 4) != 0) ++m;
                    auto band = items[k].r.getUnion (items[m - 1].r).expanded (2, 3).toFloat();
                    g.fillRoundedRectangle (band, 6.0f);
                    k = m;
                }
                else ++k;
            }
            i = j;
        }
    }

    // ---- 1. 底纹：已应用 / 选中 ----
    for (size_t i = rowBegin; i < rowEnd;)
    {
        const int line = items[i].line;
        size_t j = i;
        while (j < rowEnd && items[j].line == line) ++j;

        for (size_t k = i; k < j;)
        {
            const uint8_t st = flags[k - rowBegin] & 3;
            size_t m = k + 1;
            while (m < j && (flags[m - rowBegin] & 3) == st) ++m;

            if (st != 0)
            {
                auto band = items[k].r.getUnion (items[m - 1].r).expanded (2, 3).toFloat();
                if (st & 1)
                {
                    g.setColour (Theme::amber.withAlpha (0.94f));
                    g.fillRoundedRectangle (band, 6.0f);
                }
                else
                {
                    g.setColour (Theme::teal.withAlpha (0.14f));
                    g.fillRoundedRectangle (band, 6.0f);
                    // 已应用段增加底边 2px 冰青碧下划线，色觉与形态双重标识
                    g.setColour (Theme::teal.withAlpha (0.85f));
                    g.fillRoundedRectangle (band.getX() + 3.0f, band.getBottom() - 2.5f,
                                            juce::jmax (4.0f, band.getWidth() - 6.0f), 2.0f, 1.0f);
                }
            }
            k = m;
        }
        i = j;
    }

    // 悬停（items[w].word == w，O(1) 定位）
    if (hoveredWord >= 0 && hoveredWord < (int) items.size() && ! owner.isWordSelected (hoveredWord))
    {
        const auto& it = items[(size_t) hoveredWord];
        if (it.word == hoveredWord && it.r.getBottom() >= clipTop && it.r.getY() <= clipBot)
        {
            g.setColour (Theme::elevated.withAlpha (0.75f));
            g.fillRoundedRectangle (it.r.expanded (2, 3).toFloat(), 6.0f);
        }
    }

    // ---- 2. 词文字 ----
    g.setFont (wordFont);
    for (size_t idx = rowBegin; idx < rowEnd; ++idx)
    {
        const auto& it = items[idx];
        const int i = it.word;
        const uint8_t f = flags[idx - rowBegin];
        const bool selected    = (f & 1) != 0;
        const bool applied     = (f & 2) != 0;
        const bool match       = (f & 4) != 0;
        const bool playingWord = (i == playingIdx);

        if (playingWord)
        {
            g.setColour (Theme::teal);
            g.fillRoundedRectangle (it.r.expanded (2, 3).toFloat(), 6.0f);
        }

        if (playingWord || selected)      g.setColour (Theme::amberText);
        else if (match)                   g.setColour (Theme::amberBright);
        else if (applied)                 g.setColour (Theme::teal);
        else                              g.setColour (Theme::textPrimary);

        g.drawText (owner.words[(size_t) i].text, it.r, juce::Justification::centred);
    }

    // ---- 3. 点击光标（O(1) 定位） ----
    if (owner.caretWord >= 0 && owner.caretWord < (int) items.size() && owner.caretVisible)
    {
        const auto& it = items[(size_t) owner.caretWord];
        if (it.word == owner.caretWord && it.r.getBottom() >= clipTop && it.r.getY() <= clipBot)
        {
            g.setColour (Theme::teal);
            g.fillRect (it.r.getX() - 2, it.r.getY() - 2, 2, it.r.getHeight() + 4);
        }
    }

    // ---- 4. 原文标点（同样按可视区裁剪） ----
    auto pFirst = std::lower_bound (punctItems.begin(), punctItems.end(), clipTop,
                                    [] (const Item& pt, int y) { return pt.r.getBottom() < y; });
    auto pLast  = std::upper_bound (pFirst, punctItems.end(), clipBot,
                                    [] (int y, const Item& pt) { return y < pt.r.getY(); });
    g.setColour (Theme::textSecondary);
    for (auto it = pFirst; it != pLast; ++it)
        g.drawText (it->label, it->r, juce::Justification::centredLeft);
}

int MainComponent::TranscriptPane::hitTest (juce::Point<int> p) const
{
    for (const auto& it : items)
        if (it.word >= 0 && it.r.expanded (1, 3).contains (p)) return it.word;
    return -1;
}

// 拖动时的命中：先取纵向最近的一行，再在该行里取横向最近的词。
// 台词是连续排版的，换行处必然经过行末空白 / 行间空隙；如果只认“精确压在词块上”，
// 鼠标一进空白就不更新，表现出来就是「换到下一行就选不动了」。
int MainComponent::TranscriptPane::hitNearest (juce::Point<int> p) const
{
    if (items.empty()) return -1;

    // 超出面板上下边界太多就不算（避免拖到波形区还在选台词）
    if (! getLocalBounds().expanded (8, 48).contains (p)) return -1;

    int bestLine = -1, bestDy = std::numeric_limits<int>::max();
    for (const auto& it : items)
    {
        if (it.word < 0) continue;
        const int dy = std::abs (it.r.getCentreY() - p.y);
        if (dy < bestDy) { bestDy = dy; bestLine = it.line; }
    }
    if (bestLine < 0) return -1;

    int best = -1, bestDx = std::numeric_limits<int>::max();
    for (const auto& it : items)
    {
        if (it.word < 0 || it.line != bestLine) continue;
        const int dx = std::abs (it.r.getCentreX() - p.x);
        if (dx < bestDx) { bestDx = dx; best = it.word; }
    }
    return best;
}

juce::Point<int> MainComponent::TranscriptPane::wordCentreForTest (int wordIndex) const
{
    for (const auto& it : items)
        if (it.word == wordIndex)
            return it.r.getCentre();
    return { -1, -1 };
}

void MainComponent::TranscriptPane::mouseDown (const juce::MouseEvent& e)
{
    int idx = hitTest (e.getPosition());
    if (idx < 0) idx = hitNearest (e.getPosition());   // 点在行末/行间空白也能开始拖选
    if (idx < 0) return;

    if (e.mods.isPopupMenu())
    {
        anchorWord = -1;
        // 命中的词若已在刚拖好的多选里：选区一律不动（右键 = 编辑这一段）。
        // 这里绝不能无条件 selectSingleWord —— 那会把整段缩成一个词，"编辑"就只能改一个字。
        const bool insideSel = owner.selFirst >= 0
                               && idx >= owner.selFirst && idx <= owner.selLast;
        if (! insideSel)
            owner.selectSingleWord (idx);
        owner.showWordMenu (idx, e.getScreenPosition());
        return;
    }

    // 记录第一次按下前的多选区：JUCE 在 mouseDoubleClick 前必先发 mouseDown，
    // 若此处直接清空选区则双击多选区内的词只能改单词。保留快照供 mouseDoubleClick 还原。
    if (e.getNumberOfClicks() == 1)
    {
        dblClickSelFirst = owner.selFirst;
        dblClickSelLast  = owner.selLast;
    }

    anchorWord   = idx;
    lastDragWord = -1;             // 注意：不能等于锚点，否则同词内拖动会被「重复词」判断挡掉
    dragPastThreshold = false;
    // 按下先只放光标；若随后拖动，mouseDrag 会用锚点生成选区
    owner.grabKeyboardFocus();   // 焦点离开搜索框，空格键才能交回 MainComponent 播放
    owner.setCursorWord (idx);
}

void MainComponent::TranscriptPane::mouseDoubleClick (const juce::MouseEvent& e)
{
    const int idx = hitTest (e.getPosition());
    if (idx < 0) return;
    if (dblClickSelFirst >= 0 && dblClickSelLast > dblClickSelFirst
        && idx >= dblClickSelFirst && idx <= dblClickSelLast
        && dblClickSelLast < (int) owner.words.size())
    {
        owner.selFirst = dblClickSelFirst;
        owner.selLast  = dblClickSelLast;
    }
    dblClickSelFirst = dblClickSelLast = -1;
    owner.showWordEditBox (idx);
}

void MainComponent::TranscriptPane::mouseDrag (const juce::MouseEvent& e)
{
    if (anchorWord < 0) return;
    // 点击只放光标；拖开 5px 以上才生成选区（最少 1 词，可到多词）。
    // 距离用事件自带的「本次按下点」算，而不是 getDistanceFromDragStart()：
    // 后者取的是鼠标源自己的拖拽状态，自检合成的事件没有源状态、恒为 0，
    // 于是所有合成拖动都被当成「没拖开」直接 return，测不到选区生成。
    if (! dragPastThreshold && e.getMouseDownPosition().toFloat().getDistanceFrom (e.position) < 5.0)
        return;
    dragPastThreshold = true;

    // 1) 先处理边缘自动滚动：台词很多、一屏放不下时，靠这一条才能连续选到屏幕外的行。
    //    必须先滚再算命中——滚动会改变本地坐标与屏幕点的对应关系。
    if (auto* vp = findParentComponentOfClass<juce::Viewport>())
        if (vp->canScrollVertically())
        {
            const auto view = vp->getViewArea();          // 本组件坐标系里的可视区
            const int margin = 26, step = 14;
            int dy = 0;
            const int yNow = getLocalPoint (nullptr, e.getScreenPosition()).y;
            if (yNow > view.getBottom() - margin)      dy =  step;
            else if (yNow < view.getY() + margin)      dy = -step;

            if (dy != 0)
            {
                const int maxY = juce::jmax (0, getHeight() - view.getHeight());
                const int y    = juce::jlimit (0, maxY, vp->getViewPositionY() + dy);
                if (y != vp->getViewPositionY())
                    vp->setViewPosition (vp->getViewPositionX(), y);
            }
        }

    // 2) 命中最近的词并扩展选区（用屏幕点重新换算，滚动之后也准确）
    const int idx = hitNearest (getLocalPoint (nullptr, e.getScreenPosition()));
    if (idx < 0) return;

    // 同一目标词重复投递就不再回灌选区（省得每帧重排 + 重设状态栏）；
    // 但「第一次拖开」必须成块，哪怕命中的还是按下的那个词——这就是 1 词选区。
    if (idx == lastDragWord) return;

    lastDragWord = idx;
    owner.selectWordRange (anchorWord, idx);
}

void MainComponent::TranscriptPane::mouseUp (const juce::MouseEvent&)
{
    if (anchorWord >= 0)
    {
        anchorWord   = -1;
        lastDragWord = -1;
        dragPastThreshold = false;
        owner.commitWordSelection();   // 松开后才回载该段的插件链与电平/声像
    }
}

void MainComponent::TranscriptPane::mouseMove (const juce::MouseEvent& e)
{
    const int idx = hitTest (e.getPosition());
    if (idx != hoveredWord)
    {
        hoveredWord = idx;
        repaint();
    }
}

void MainComponent::TranscriptPane::mouseExit (const juce::MouseEvent&)
{
    if (hoveredWord >= 0)
    {
        hoveredWord = -1;
        repaint();
    }
}

void MainComponent::TranscriptPane::ensureWordVisible (int wordIndex)
{
    auto* vp = findParentComponentOfClass<juce::Viewport>();
    if (vp == nullptr) return;

    for (const auto& it : items)
        if (it.word == wordIndex)
        {
            const auto view = vp->getViewArea();
            if (! view.contains (it.r))
            {
                const int maxY = juce::jmax (0, getHeight() - view.getHeight());
                vp->setViewPosition (0, juce::jlimit (0, maxY, it.r.getY() - view.getHeight() / 3));
            }
            return;
        }
}

void MainComponent::refreshTranscript()
{
    if (wordViewport.getWidth() <= 0) return;

    const int contentW = juce::jmax (160, wordViewport.getWidth() - 16);
    const int contentH = transcript.layoutAtWidth (contentW);
    transcript.setSize (contentW, juce::jmax (contentH, wordViewport.getHeight()));
    transcript.repaint();
}

