#include "MainComponent.h"
#include "McpServer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

//==============================================================================
// ---- VST3 扫描：后台线程 + 进度遮罩 + 结果持久化 ----
MainComponent::ScanOverlay::ScanOverlay (std::shared_ptr<ScanState> stateIn, bool fullRescan,
                                        std::function<void()> onCancelIn, std::function<void()> onAbortIn)
    : state (std::move (stateIn)), onCancel (std::move (onCancelIn)), onAbort (std::move (onAbortIn))
{
    setInterceptsMouseClicks (true, true);
    setWantsKeyboardFocus (true);

    titleLabel.setFont (vmUiFont (16.0f));
    titleLabel.setColour (juce::Label::textColourId, Theme::textPrimary);
    titleLabel.setText (juce::String::fromUTF8 (fullRescan ? "正在重新扫描本机全部插件…"
                                                            : "首次启动：正在扫描本机插件…"),
                        juce::dontSendNotification);
    titleLabel.setMinimumHorizontalScale (0.0f);

    fileLabel.setFont (vmUiFont (13.0f));
    fileLabel.setColour (juce::Label::textColourId, Theme::textSecondary);
    fileLabel.setMinimumHorizontalScale (0.0f);

    percentLabel.setFont (vmUiFont (14.0f));
    percentLabel.setColour (juce::Label::textColourId, Theme::amber);
    percentLabel.setJustificationType (juce::Justification::centredRight);

    cancelButton.setButtonText (juce::String::fromUTF8 ("取消扫描"));
    cancelButton.onClick = [this] { if (onCancel) onCancel(); };
    cancelButton.setColour (juce::TextButton::buttonColourId, Theme::surface);
    cancelButton.setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
    cancelButton.setColour (juce::TextButton::textColourOffId, Theme::textPrimary);

    addAndMakeVisible (titleLabel);
    addAndMakeVisible (fileLabel);
    addAndMakeVisible (percentLabel);
    addAndMakeVisible (cancelButton);

    startTimerHz (30);
}

void MainComponent::ScanOverlay::timerCallback()
{
    const double p = state->progress.load();
    percentLabel.setText (juce::String (juce::jlimit (0, 100, (int) (p * 100.0))) + " %",
                          juce::dontSendNotification);

    // 当前文件名（线程用互斥锁写入）
    {
        std::lock_guard<std::mutex> l (state->lock);
        auto now = juce::String::fromUTF8 (state->currentFile.c_str());
        if (now != lastFile) { lastFile = now; fileLabel.setText (now, juce::dontSendNotification); }
    }

    if (state->cancelRequested.load())
    {
        if (! cancelAsked)
        {
            cancelAsked = true;
            abortAt = juce::Time::getMillisecondCounterHiRes() + 4000.0;
            cancelButton.setEnabled (false);
            titleLabel.setText (juce::String::fromUTF8 ("正在取消…等待当前插件返回"),
                                juce::dontSendNotification);
        }
        // 取消后 4 秒线程仍卡在某个插件里：判定该插件无响应，放弃等待。
        // 必须异步投递并立刻 return：abortScan 会 reset(scanOverlay) 销毁 this，同步调用后
        // 继续执行成员代码（包括下方 repaint）属于 UAF。
        if (! state->finished.load() && juce::Time::getMillisecondCounterHiRes() > abortAt)
        {
            stopTimer();
            if (auto cb = onAbort)
                juce::MessageManager::callAsync (std::move (cb));
            return;
        }
    }

    repaint();
}

void MainComponent::ScanOverlay::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colours::black.withAlpha (0.72f));

    const auto card = getLocalBounds().withSizeKeepingCentre (580, 214).toFloat();
    g.setColour (Theme::surface);
    g.fillRoundedRectangle (card, 10.0f);
    g.setColour (Theme::strongBorder);
    g.drawRoundedRectangle (card, 10.0f, 1.0f);

    g.setColour (Theme::elevated);
    g.fillRoundedRectangle (barArea, 5.0f);
    auto fill = barArea;
    fill.setWidth (barArea.getWidth() * (float) juce::jlimit (0.0, 1.0, state->progress.load()));
    if (fill.getWidth() > 8.0f)
    {
        g.setColour (Theme::amber);
        g.fillRoundedRectangle (fill, 5.0f);
    }
}

void MainComponent::ScanOverlay::resized()
{
    auto area = getLocalBounds().withSizeKeepingCentre (580, 214);

    auto row = area.removeFromTop (30).reduced (28, 0);
    percentLabel.setBounds (row.removeFromRight (80));
    titleLabel.setBounds (row);

    area.removeFromTop (10);
    barArea = area.removeFromTop (12).reduced (28, 0).toFloat();

    area.removeFromTop (12);
    fileLabel.setBounds (area.removeFromTop (44).reduced (28, 0));
    cancelButton.setBounds (area.removeFromBottom (30).removeFromRight (124));
}

//==============================================================================
// ---- 识别进度遮罩 ----
MainComponent::TaskOverlay::TaskOverlay (const juce::String& titleIn, std::shared_ptr<AsrState> stateIn,
                                         std::function<void ()> onCancelIn)
    : state (std::move (stateIn)), onCancel (std::move (onCancelIn))
{
    setInterceptsMouseClicks (true, true);

    titleLabel.setFont (vmUiFont (15.0f));
    titleLabel.setColour (juce::Label::textColourId, Theme::textPrimary);
    titleLabel.setText (titleIn, juce::dontSendNotification);
    titleLabel.setMinimumHorizontalScale (0.0f);

    detailLabel.setFont (vmUiFont (13.0f));
    detailLabel.setColour (juce::Label::textColourId, Theme::textSecondary);
    detailLabel.setMinimumHorizontalScale (0.0f);

    percentLabel.setFont (vmUiFont (14.0f));
    percentLabel.setColour (juce::Label::textColourId, Theme::amber);
    percentLabel.setJustificationType (juce::Justification::centredRight);

    cancelButton.setButtonText (juce::String::fromUTF8 ("取消"));
    cancelButton.setTooltip (juce::String::fromUTF8 ("停止本次识别"));
    cancelButton.onClick = [this]
    {
        if (cancelAsked) return;
        cancelAsked = true;
        cancelButton.setEnabled (false);
        percentLabel.setText (juce::String::fromUTF8 ("取消中"), juce::dontSendNotification);
        if (onCancel) onCancel();   // 写下 .cancel，脚本那边 0.25 秒内杀掉 crispasr
    };
    cancelButton.setColour (juce::TextButton::buttonColourId, Theme::surface);
    cancelButton.setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
    cancelButton.setColour (juce::TextButton::textColourOffId, Theme::textPrimary);
    cancelButton.setColour (juce::TextButton::textColourOnId, Theme::textPrimary);

    addAndMakeVisible (titleLabel);
    addAndMakeVisible (percentLabel);
    addAndMakeVisible (detailLabel);
    addAndMakeVisible (cancelButton);

    startTimerHz (30);
}

void MainComponent::TaskOverlay::timerCallback()
{
    ++animTick;
    // 进度文件由后台 wordThread 轮询解析写入 state，UI 线程不再每帧同步读盘
    const double p = state->progress.load();
    bool needRepaint = (p < 0.0);   // 未出确定进度时驱动滑动动画

    if (cancelAsked || state->cancelRequested.load())
    {
        percentLabel.setText (juce::String::fromUTF8 ("取消中"), juce::dontSendNotification);
    }
    else if (std::abs (p - lastPaintedProgress) > 1.0e-4)
    {
        lastPaintedProgress = p;
        needRepaint = true;
        percentLabel.setText (p < 0.0 ? juce::String::fromUTF8 ("…")
                                      : juce::String (juce::jlimit (0, 100, (int) (p * 100.0))) + " %",
                              juce::dontSendNotification);
    }

    juce::String d;
    {
        std::lock_guard<std::mutex> l (state->lock);
        d = juce::String::fromUTF8 (state->detail.c_str());
    }
    if (d != lastDetail)
    {
        lastDetail = d;
        detailLabel.setText (d, juce::dontSendNotification);
        needRepaint = true;
    }

    if (needRepaint)
        repaint();
}

void MainComponent::TaskOverlay::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colours::black.withAlpha (0.60f));

    const auto card = getLocalBounds().withSizeKeepingCentre (540, 138).toFloat();
    g.setColour (Theme::surface);
    g.fillRoundedRectangle (card, 10.0f);
    g.setColour (Theme::strongBorder);
    g.drawRoundedRectangle (card, 10.0f, 1.0f);

    const double p = state->progress.load();
    g.setColour (Theme::elevated);
    g.fillRoundedRectangle (barArea, 5.0f);

    if (p >= 0.0)
    {
        auto fill = barArea;
        fill.setWidth (barArea.getWidth() * (float) juce::jlimit (0.0, 1.0, p));
        if (fill.getWidth() > 6.0f)
        {
            g.setColour (Theme::amber);
            g.fillRoundedRectangle (fill, 5.0f);
        }
    }
    else
    {
        // 还没收到任何进度（模型在加载）：来回滑动的亮条，表示"在忙"，不是卡在 0%
        const float w = barArea.getWidth() * 0.26f;
        const double phase = (animTick % 100) / 100.0;
        const double tri = phase < 0.5 ? phase * 2.0 : (1.0 - phase) * 2.0;
        const auto fill = barArea.withWidth (w)
                                    .withX (barArea.getX() + (float) ((barArea.getWidth() - w) * tri));
        g.setColour (Theme::amber.withAlpha (0.85f));
        g.fillRoundedRectangle (fill, 5.0f);
    }
}

void MainComponent::TaskOverlay::resized()
{
    auto area = getLocalBounds().withSizeKeepingCentre (540, 138);

    auto row = area.removeFromTop (30).reduced (26, 0);
    percentLabel.setBounds (row.removeFromRight (80));
    titleLabel.setBounds (row);

    area.removeFromTop (12);
    barArea = area.removeFromTop (14).reduced (26, 0).toFloat();

    area.removeFromTop (10);
    detailLabel.setBounds (area.removeFromTop (20).reduced (26, 0));
    cancelButton.setBounds (area.removeFromBottom (28).removeFromRight (96));
}

void MainComponent::showTaskOverlay (const juce::String& title, const std::shared_ptr<AsrState>& state)
{
    closeTaskOverlay();
    taskOverlay = std::make_unique<TaskOverlay> (title, state,
        [state] { requestTaskCancel (state); });
    addAndMakeVisible (taskOverlay.get());
    taskOverlay->setBounds (getLocalBounds());
    taskOverlay->toFront (false);
}

void MainComponent::closeTaskOverlay()
{
    if (taskOverlay != nullptr)
    {
        taskOverlay->setVisible (false);
        taskOverlay.reset();
    }
}

//==============================================================================
// ---- 插件选择对话框（仿 DAW 插件浏览器）----
namespace
{
    // VST3 分类标签 -> 中文条目名，按常用程度排列
    const struct { const char* tag; const char* label; } functionCategories[] = {
        { "Vocals",      "人声 Vocals" },
        { "Dynamics",    "动态 Dynamics" },
        { "EQ",          "均衡 EQ" },
        { "Restoration", "修复降噪 Restoration" },
        { "Pitch Shift", "音高变调 Pitch Shift" },
        { "Reverb",      "混响 Reverb" },
        { "Delay",       "延迟 Delay" },
        { "Modulation",  "调制 Modulation" },
        { "Distortion",  "失真饱和 Distortion" },
        { "Filter",      "滤波 Filter" },
        { "Spatial",     "空间 Spatial" },
        { "Analyzer",    "分析测量 Analyzer" },
        { "Mastering",   "母带 Mastering" },
        { "Tools",       "工具 Tools" },
        { "Generator",   "生成器 Generator" },
        { "Instrument",  "乐器 Instrument" },
        { "Other",       "其他 Other" },
    };
    const int numFunctionCategories = (int) (sizeof (functionCategories) / sizeof (functionCategories[0]));
    const char* const structuralTags[] = { "Fx", "Synth", "Sampler", "Drum", "OnlyARA" };
    const char* const allLabel           = "全部";
    const char* const uncategorisedLabel = "未分类 Uncategorized";
    const char* const unknownVendorLabel = "Unknown";

    juce::StringArray functionLabelsOf (const juce::PluginDescription& d)
    {
        auto tags = juce::StringArray::fromTokens (d.category, "|", "");
        juce::StringArray result;
        for (int i = 0; i < tags.size(); ++i)
        {
            auto tag = tags[i].trim();
            if (tag.isEmpty()) continue;

            bool structural = false;
            for (auto* s : structuralTags)
                if (tag == s) structural = true;
            if (structural) continue;

            const char* label = nullptr;
            for (int c = 0; c < numFunctionCategories; ++c)
                if (tag == functionCategories[c].tag) label = functionCategories[c].label;

            result.addIfNotAlreadyThere (label != nullptr ? juce::String::fromUTF8 (label) : tag);
        }
        if (result.isEmpty())
            result.add (juce::String::fromUTF8 (uncategorisedLabel));
        return result;
    }

    // 记住上次打开时的分页与条目，下次打开沿用
    int lastTabIndex    = 0;
    int lastSideIndex   = 0;
}

// 左侧分类列表：独立的 ListBoxModel，条目名 + 插件数
class MainComponent::PluginChooser::SideList : public juce::ListBox, private juce::ListBoxModel
{
public:
    explicit SideList (PluginChooser& o) : owner (o)
    {
        setModel (this);
        setRowHeight (28);
        setColour (juce::ListBox::backgroundColourId, Theme::canvas);
        setOutlineThickness (0);
    }

    ~SideList() override { setModel (nullptr); }

private:
    int getNumRows() override { return owner.sideNames.size(); }

    void paintListBoxItem (int row, juce::Graphics& g, int width, int height, bool selected) override
    {
        if (row < 0 || row >= owner.sideNames.size()) return;

        const bool isAll = (row == 0);
        g.fillAll (selected ? Theme::amber.withAlpha (0.12f)
                            : (isAll ? Theme::elevated.withAlpha (0.35f) : Theme::canvas));
        if (selected)
        {
            g.setColour (Theme::amber);
            g.fillRect (0, 0, 3, height);
        }

        g.setFont (vmUiFont (isAll ? 14.0f : 13.5f));
        g.setColour (selected ? Theme::amber : (isAll ? Theme::textPrimary : Theme::textSecondary));
        g.drawText (owner.sideNames[row], 12, 0, width - 58, height, juce::Justification::centredLeft, true);

        g.setFont (vmUiFont (12.0f));
        g.setColour (Theme::textMuted);
        g.drawText (juce::String (owner.sideCounts[row]), width - 50, 0, 38, height,
                    juce::Justification::centredRight, false);
    }

    void listBoxItemClicked (int row, const juce::MouseEvent&) override
    {
        if (row < 0 || row >= owner.sideNames.size()) return;
        owner.sideIndex = row;
        lastSideIndex   = row;
        owner.refreshList();

        // 点完分类直接回到搜索框，接着敲键盘即可在当前分类内搜索（SafePointer 防 30ms 内关窗 UAF）
        juce::Component::SafePointer<juce::TextEditor> safeSearch (&owner.searchBox);
        juce::Timer::callAfterDelay (30, [safeSearch]
        {
            if (safeSearch != nullptr && safeSearch->isShowing())
                safeSearch->grabKeyboardFocus();
        });
    }

    void listBoxItemDoubleClicked (int, const juce::MouseEvent&) override {}

    PluginChooser& owner;
};

MainComponent::PluginChooser::PluginChooser (juce::Array<juce::PluginDescription> typesIn, int slotIn,
                                             const juce::String& preferredIdentifierIn)
    : allTypes (std::move (typesIn)), slotIndex (slotIn), preferredIdentifier (preferredIdentifierIn)
{
    // 预计算每个插件的功能标签、厂商名和小写搜索键，避免每次击键重复解析 category
    allMeta.reserve ((size_t) allTypes.size());
    for (int i = 0; i < allTypes.size(); ++i)
    {
        const auto& d = allTypes.getReference (i);
        PluginMeta meta;
        meta.funcLabels = functionLabelsOf (d);
        const auto v = d.manufacturerName.trim();
        meta.vendor = v.isEmpty() ? juce::String::fromUTF8 (unknownVendorLabel) : v;
        meta.searchKey = (d.name + " " + d.manufacturerName + " " + d.category + " "
                          + meta.funcLabels.joinIntoString (" ")).toLowerCase();
        allMeta.push_back (std::move (meta));
    }

    setInterceptsMouseClicks (true, true);
    setWantsKeyboardFocus (true);

    titleLabel.setFont (vmUiFont (16.0f));
    titleLabel.setColour (juce::Label::textColourId, Theme::textPrimary);
    titleLabel.setText (juce::String::fromUTF8 ("选择要加载到 槽 ") + juce::String (slotIndex + 1)
                        + juce::String::fromUTF8 (" 的插件"),
                        juce::dontSendNotification);

    searchBox.setMultiLine (false, false);
    searchBox.setReturnKeyStartsNewLine (false);
    searchBox.setFont (vmUiFont (15.0f));
    searchBox.setTextToShowWhenEmpty (juce::String::fromUTF8 ("搜索当前分类：名称 / 厂商 / 分类…   Enter 加载 · Esc 取消"),
                                      Theme::textMuted);
    searchBox.setColour (juce::TextEditor::backgroundColourId, Theme::canvas);
    searchBox.setColour (juce::TextEditor::textColourId, Theme::textPrimary);
    searchBox.setColour (juce::TextEditor::outlineColourId, Theme::strongBorder);
    searchBox.setColour (juce::TextEditor::highlightColourId, Theme::amber.withAlpha (0.35f));
    searchBox.setColour (juce::TextEditor::highlightedTextColourId, Theme::textPrimary);
    searchBox.setColour (juce::CaretComponent::caretColourId, Theme::amber);
    searchBox.onReturnKey = [this] { accept (listBox.getSelectedRow()); };
    searchBox.onEscapeKey = [this] { exitModalState (0); };

    listBox.setModel (this);
    listBox.setRowHeight (30);
    listBox.setColour (juce::ListBox::backgroundColourId, Theme::canvas);
    listBox.setOutlineThickness (0);

    countLabel.setFont (vmUiFont (12.5f));
    countLabel.setColour (juce::Label::textColourId, Theme::textSecondary);

    okButton.setButtonText (juce::String::fromUTF8 ("加载"));
    okButton.onClick = [this] { accept (listBox.getSelectedRow()); };
    okButton.setColour (juce::TextButton::buttonColourId, Theme::amber);
    okButton.setColour (juce::TextButton::buttonOnColourId, Theme::amber);
    okButton.setColour (juce::TextButton::textColourOffId, Theme::amberText);
    okButton.setColour (juce::TextButton::textColourOnId, Theme::amberText);

    cancelButton.setButtonText (juce::String::fromUTF8 ("取消"));
    cancelButton.onClick = [this] { exitModalState (0); };
    cancelButton.setColour (juce::TextButton::buttonColourId, Theme::surface);
    cancelButton.setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
    cancelButton.setColour (juce::TextButton::textColourOffId, Theme::textPrimary);

    // 分页按钮：两段拼在一起的选项卡，选中项琥珀底
    const char* const tabNames[] = { "功能分类", "厂商" };
    for (int i = 0; i < 2; ++i)
    {
        tabButtons[i].setButtonText (juce::String::fromUTF8 (tabNames[i]));
        tabButtons[i].onClick = [this, i] { setTab (i); };
        tabButtons[i].setColour (juce::TextButton::buttonColourId, Theme::surface);
        tabButtons[i].setColour (juce::TextButton::buttonOnColourId, Theme::amber);
        tabButtons[i].setColour (juce::TextButton::textColourOffId, Theme::textSecondary);
        tabButtons[i].setColour (juce::TextButton::textColourOnId, Theme::amberText);
        addAndMakeVisible (tabButtons[i]);
    }
    tabButtons[0].setConnectedEdges (juce::Button::ConnectedOnRight);
    tabButtons[1].setConnectedEdges (juce::Button::ConnectedOnLeft);

    sideList = std::make_unique<SideList> (*this);
    addAndMakeVisible (sideList.get());

    // 滚动条换成主题色（默认的浅蓝色滚动条在深色界面里很突兀）
    for (auto* bar : { &listBox.getVerticalScrollBar(), &sideList->getVerticalScrollBar(),
                       &listBox.getHorizontalScrollBar(), &sideList->getHorizontalScrollBar() })
    {
        bar->setColour (juce::ScrollBar::thumbColourId, Theme::strongBorder);
        bar->setColour (juce::ScrollBar::trackColourId, Theme::canvas);
        bar->setColour (juce::ScrollBar::backgroundColourId, Theme::canvas);
    }

    addAndMakeVisible (titleLabel);
    addAndMakeVisible (searchBox);
    addAndMakeVisible (listBox);
    addAndMakeVisible (countLabel);
    addAndMakeVisible (okButton);
    addAndMakeVisible (cancelButton);

    const int wantedSide = lastSideIndex;
    tabIndex = -1;
    setTab (lastTabIndex);
    if (wantedSide > 0 && wantedSide < sideNames.size())
    {
        sideIndex = lastSideIndex = wantedSide;
        sideList->selectRow (sideIndex, false, juce::dontSendNotification);
    }
    refreshList();

    // 不抢焦点：让搜索框的提示文字保持可见；直接打字会在 keyPressed 里转给搜索框。
    // 过滤直接挂 onTextChange：以前这里 startTimerHz (20) 轮询 getText()，白跑一个定时器。
    searchBox.onTextChange = [this] { searchQueryChanged(); };
}

MainComponent::PluginChooser::~PluginChooser()
{
    listBox.setModel (nullptr);
}

void MainComponent::PluginChooser::setTab (int index)
{
    tabIndex      = index;
    lastTabIndex  = index;
    sideIndex     = 0;     // 两个分页的条目含义不同，切换后回到「全部」
    lastSideIndex = 0;

    for (int i = 0; i < 2; ++i)
        tabButtons[i].setToggleState (i == index, juce::dontSendNotification);

    rebuildSidebar();
    sideList->updateContent();
    sideList->selectRow (0, false, juce::dontSendNotification);
    refreshList();
}

void MainComponent::PluginChooser::rebuildSidebar()
{
    // 0 = 功能分类：一个插件带几个功能标签就出现在几个条目下；1 = 厂商
    juce::StringArray keys;
    juce::Array<int>   counts;
    auto bump = [&] (const juce::String& key)
    {
        const int i = keys.indexOf (key);
        if (i < 0) { keys.add (key); counts.add (1); }
        else       ++counts.getReference (i);
    };

    for (int i = 0; i < allTypes.size(); ++i)
    {
        const auto& meta = allMeta[(size_t) i];
        if (tabIndex == 1)
            bump (meta.vendor);
        else
            for (int k = 0; k < meta.funcLabels.size(); ++k) bump (meta.funcLabels[k]);
    }

    // 排序：功能分页按预设顺序（未识别的标签排其后，按字母；「未分类」垫底），厂商分页按字母
    auto rank = [&] (const juce::String& key) -> int
    {
        if (tabIndex != 0) return 0;
        if (key == juce::String::fromUTF8 (uncategorisedLabel)) return 200000;
        for (int c = 0; c < numFunctionCategories; ++c)
            if (key == functionCategories[c].label) return c;
        return 100000;
    };
    std::vector<int> order;
    for (int i = 0; i < keys.size(); ++i) order.push_back (i);
    std::sort (order.begin(), order.end(), [&] (int a, int b)
    {
        const int ra = rank (keys[a]), rb = rank (keys[b]);
        if (ra != rb) return ra < rb;
        return keys[a].compareIgnoreCase (keys[b]) < 0;
    });

    sideNames.clear();
    sideCounts.clear();
    sideNames.add (juce::String::fromUTF8 (allLabel));
    sideCounts.add (allTypes.size());
    for (auto i : order)
    {
        sideNames.add (keys[i]);
        sideCounts.add (counts[i]);
    }
}

void MainComponent::PluginChooser::applyFilter()
{
    const auto query = searchBox.getText().trim().toLowerCase();
    const bool filterSide = (sideIndex > 0 && sideIndex < sideNames.size());
    const auto wantedSide = filterSide ? sideNames[sideIndex] : juce::String();

    std::vector<int> matched;
    matched.reserve ((size_t) allTypes.size());
    for (int i = 0; i < allTypes.size(); ++i)
    {
        const auto& meta = allMeta[(size_t) i];
        if (filterSide)
        {
            const bool okSide = (tabIndex == 1) ? (meta.vendor == wantedSide)
                                                : meta.funcLabels.contains (wantedSide);
            if (! okSide) continue;
        }
        if (query.isNotEmpty() && ! meta.searchKey.contains (query))
            continue;
        matched.push_back (i);
    }

    std::sort (matched.begin(), matched.end(), [&] (int a, int b)
    {
        const int c = allTypes.getReference (a).name.compareIgnoreCase (allTypes.getReference (b).name);
        return c != 0 ? c < 0 : a < b;
    });

    filtered.clearQuick();
    filtered.ensureStorageAllocated ((int) matched.size());
    for (int i : matched) filtered.add (i);

    countLabel.setText (juce::String::fromUTF8 ("共 ") + juce::String (allTypes.size())
                        + juce::String::fromUTF8 (" 个插件，当前显示 ")
                        + juce::String (filtered.size()),
                        juce::dontSendNotification);
}

void MainComponent::PluginChooser::refreshList()
{
    applyFilter();
    listBox.updateContent();

    // 默认选中：该槽之前用的插件 > 第一行
    int rowToSelect = 0;
    if (preferredIdentifier.isNotEmpty())
        for (int i = 0; i < filtered.size(); ++i)
            if (allTypes.getReference (filtered[i]).createIdentifierString() == preferredIdentifier)
                rowToSelect = i;

    listBox.setVisible (! filtered.isEmpty());
    if (! filtered.isEmpty())
        listBox.selectRow (rowToSelect, true, true);
    listBox.repaint();
    repaint();
    sideList->repaint();
}

void MainComponent::PluginChooser::searchQueryChanged()
{
    const auto query = searchBox.getText();
    if (query == lastQuery) return;
    lastQuery = query;

    applyFilter();
    listBox.updateContent();
    if (listBox.getSelectedRow() < 0 && filtered.size() > 0)
        listBox.selectRow (0, true, true);
    listBox.repaint();
}

int MainComponent::PluginChooser::getNumRows()             { return filtered.size(); }

void MainComponent::PluginChooser::paintListBoxItem (int row, juce::Graphics& g,
                                                     int width, int height, bool selected)
{
    if (row < 0 || row >= filtered.size()) return;
    const auto& d = allTypes.getReference (filtered[row]);

    g.fillAll (selected ? Theme::amber.withAlpha (0.14f)
                        : (row % 2 == 0 ? Theme::canvas : Theme::elevated.withAlpha (0.40f)));
    if (selected)
    {
        g.setColour (Theme::amber);
        g.fillRect (0, 0, 3, height);
    }

    g.setFont (vmUiFont (15.0f));
    g.setColour (selected ? Theme::amber : Theme::textPrimary);
    g.drawText (d.name, 14, 0, width - 270, height, juce::Justification::centredLeft, true);

    g.setFont (vmUiFont (12.5f));
    g.setColour (Theme::textSecondary);
    g.drawText (d.manufacturerName, width - 250, 0, 150, height, juce::Justification::centredLeft, true);
    g.drawText (d.category, width - 92, 0, 82, height, juce::Justification::centredRight, true);
}

void MainComponent::PluginChooser::listBoxItemDoubleClicked (int row, const juce::MouseEvent&)
{
    accept (row);
}

bool MainComponent::PluginChooser::keyPressed (const juce::KeyPress& key)
{
    if (key == juce::KeyPress::escapeKey) { exitModalState (0); return true; }
    if (key == juce::KeyPress::returnKey) { accept (listBox.getSelectedRow()); return true; }

    // 焦点不在搜索框时直接打字：转到搜索框（仿 DAW 的即输即搜）
    if (! key.getModifiers().isCommandDown() && ! key.getModifiers().isCtrlDown()
        && key.getTextCharacter() != 0)
    {
        searchBox.grabKeyboardFocus();
        searchBox.insertTextAtCaret (juce::String::charToString (key.getTextCharacter()));
        return true;
    }
    return false;
}

void MainComponent::PluginChooser::accept (int row)
{
    if (row < 0 || row >= filtered.size()) return;
    chosenIndex = filtered[row];
    exitModalState (1);
}

std::unique_ptr<juce::PluginDescription> MainComponent::PluginChooser::getChosenType() const
{
    if (chosenIndex < 0 || chosenIndex >= allTypes.size()) return nullptr;
    return std::make_unique<juce::PluginDescription> (allTypes.getReference (chosenIndex));
}

void MainComponent::PluginChooser::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colours::black.withAlpha (0.70f));

    const auto card = getLocalBounds().withSizeKeepingCentre (juce::jmin (940, getWidth() - 24),
                                                              juce::jmin (580, getHeight() - 24)).toFloat();
    g.setColour (Theme::panel);
    g.fillRoundedRectangle (card, 10.0f);
    g.setColour (Theme::strongBorder);
    g.drawRoundedRectangle (card, 10.0f, 1.0f);

    // 左侧分类栏底色 + 与右侧列表之间的分隔线
    if (sideList != nullptr)
    {
        const auto side = sideList->getBounds().expanded (6, 6);
        g.setColour (Theme::toolbarBg);
        g.fillRoundedRectangle (side.toFloat(), 6.0f);
        g.setColour (Theme::hairline);
        g.fillRect (side.getRight() + 2, side.getY(), 1, side.getHeight());
    }

    if (filtered.isEmpty())
    {
        g.setColour (Theme::textSecondary);
        g.setFont (vmUiFont (14.0f));
        g.drawText (juce::String::fromUTF8 (searchBox.getText().trim().isNotEmpty()
                       ? "当前分类下没有匹配的插件"
                       : "当前分类下没有插件"),
                    listBox.getBounds().toFloat(), juce::Justification::centred);
    }
}

void MainComponent::PluginChooser::resized()
{
    auto area = getLocalBounds().withSizeKeepingCentre (juce::jmin (940, getWidth() - 24),
                                                        juce::jmin (580, getHeight() - 24)).reduced (22, 18);

    titleLabel.setBounds (area.removeFromTop (28));
    area.removeFromTop (10);

    // 左侧：分页按钮 + 分类列表
    auto side = area.removeFromLeft (214);
    auto tabs = side.removeFromTop (32);
    tabButtons[0].setBounds (tabs.removeFromLeft (107));
    tabButtons[1].setBounds (tabs.removeFromLeft (107));
    side.removeFromTop (10);
    sideList->setBounds (side);

    area.removeFromLeft (14);
    searchBox.setBounds (area.removeFromTop (32));
    area.removeFromTop (10);

    auto buttons = area.removeFromBottom (32);
    cancelButton.setBounds (buttons.removeFromRight (88));  buttons.removeFromRight (8);
    okButton.setBounds (buttons.removeFromRight (72));      buttons.removeFromRight (8);
    countLabel.setBounds (buttons);
    area.removeFromTop (10);

    listBox.setBounds (area);
}

//==============================================================================
// ---- 插件原生界面：独立窗口（DAW 式）----
// 编辑器归插件实例所有，窗口只做非拥有挂载；关窗只隐藏，不销毁实例与参数。
class MainComponent::PluginWindow : public juce::DocumentWindow
{
public:
    PluginWindow (const juce::String& title, juce::AudioProcessorEditor* editorIn,
                  std::function<void()> onCloseIn)
        : juce::DocumentWindow (title, Theme::panel,
                                juce::DocumentWindow::closeButton | juce::DocumentWindow::minimiseButton),
          editor (editorIn), onClose (std::move (onCloseIn))
    {
        setUsingNativeTitleBar (true);
        setContentNonOwned (editor, true);
        setResizable (true, false);
        setResizeLimits (240, 140, 4096, 3072);
        setAlwaysOnTop (true);

        const int w = juce::jmax (520, juce::jmin (editor->getWidth(), 1500));
        const int h = juce::jmax (300, juce::jmin (editor->getHeight(), 1100));
        centreWithSize (w, h);
        setVisible (true);
    }

    void closeButtonPressed() override { if (onClose) onClose(); }

private:
    juce::AudioProcessorEditor* editor;
    std::function<void()> onClose;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginWindow)
};

std::unique_ptr<juce::AudioPluginInstance> MainComponent::takeRetiredInstance (const juce::String& identifier)
{
    for (auto it = retiredInstances.begin(); it != retiredInstances.end(); ++it)
    {
        if (*it == nullptr) continue;
        if ((*it)->getPluginDescription().createIdentifierString() == identifier)
        {
            auto out = std::move (*it);
            retiredInstances.erase (it);
            return out;
        }
    }
    return {};
}

namespace
{
    // 退休池上限。同 identifier 会被复用，池只在「换了新的插件组合」时增长，
    // 24 个已经远超正常会话能凑出的组合数；真超了就丢最老的一个（这里才真 delete）。
    constexpr size_t kMaxRetiredInstances = 24;
}

std::unique_ptr<juce::AudioPluginInstance> MainComponent::acquirePluginInstance (
        const juce::PluginDescription& desc, double rate, int blockSize, juce::String& error)
{
    if (auto reused = takeRetiredInstance (desc.createIdentifierString()))
        return reused;

    return pluginFormatManager.createPluginInstance (desc, rate, blockSize, error);
}

void MainComponent::retireInstance (std::unique_ptr<juce::AudioPluginInstance> inst)
{
    if (inst == nullptr) return;

    if (retiredInstances.size() >= kMaxRetiredInstances)
        retiredInstances.erase (retiredInstances.begin());

    inst->releaseResources();
    retiredInstances.push_back (std::move (inst));
}

void MainComponent::retireInstances (std::vector<std::unique_ptr<juce::AudioPluginInstance>> list)
{
    for (auto& inst : list)
        retireInstance (std::move (inst));
}

bool MainComponent::alignDeviceToSampleRate (double wantedRate)
{
    if (wantedRate <= 0.0) return true;

    auto setup = deviceManager.getAudioDeviceSetup();
    if (std::abs (setup.sampleRate - wantedRate) < 0.5) return true;

    setup.sampleRate = wantedRate;
    if (! deviceManager.setAudioDeviceSetup (setup, true).isEmpty())
        return false;

    return std::abs (deviceManager.getAudioDeviceSetup().sampleRate - wantedRate) < 0.5;
}

void MainComponent::releaseSlot (Slot& slot, bool keepForReuse)
{
    // 拆除顺序很关键：先拆内容 → 删编辑器 → 销毁窗口 → 释放或退休实例。
    slot.bypassed = false;

    if (slot.window != nullptr)
    {
        slot.window->clearContentComponent();

        if (slot.editor != nullptr)
        {
            juce::AudioProcessorEditor* ed = slot.editor;
            slot.editor = nullptr;
            delete ed;
        }

        slot.window->setVisible (false);
        slot.window.reset();
    }
    else if (slot.editor != nullptr)
    {
        juce::AudioProcessorEditor* ed = slot.editor;
        slot.editor = nullptr;
        delete ed;
    }

    if (slot.instance != nullptr)
    {
        if (keepForReuse)
        {
            retireInstance (std::move (slot.instance));
        }
        else
        {
            slot.instance->releaseResources();
            slot.instance.reset();
        }
    }
}

void MainComponent::resetSlot (Slot& slot, bool keepForReuse)
{
    releaseSlot (slot, keepForReuse);
    slot.name.clear();
    slot.identifier.clear();
    slot.state.reset();
}

void MainComponent::clearSlot (int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= 6) return;
    stopPlayback();
    resetSlot (current.slots[(size_t) slotIndex], true);
    invalidateChainLink();
    updateSlotButtonText (slotIndex);

    setStatus (juce::String::fromUTF8 ("槽 ") + juce::String (slotIndex + 1)
               + juce::String::fromUTF8 (" 已清空"));
}


void MainComponent::closeSlotWindow (int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= 6) return;
    if (auto& w = current.slots[slotIndex].window)
        w->setVisible (false);
}

void MainComponent::showSlotWindow (int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= 6) return;

    auto& slot = current.slots[slotIndex];
    if (slot.instance == nullptr) return;

    if (slot.window != nullptr)
    {
        slot.window->setVisible (true);
        slot.window->setMinimised (false);
        slot.window->toFront (true);
        return;
    }

    slot.editor = slot.instance->createEditorIfNeeded();
    if (slot.editor == nullptr)
    {
        setStatus (juce::String::fromUTF8 ("「") + slot.name
                   + juce::String::fromUTF8 ("」没有提供图形界面，参数按默认/上次状态参与处理"));
        return;
    }

    slot.window = std::make_unique<PluginWindow> (
        juce::String::fromUTF8 ("槽 ") + juce::String (slotIndex + 1)
            + juce::String::fromUTF8 (" — ") + slot.name,
        slot.editor,
        [this, slotIndex] { closeSlotWindow (slotIndex); });

    setStatus (juce::String::fromUTF8 ("已打开「") + slot.name
               + juce::String::fromUTF8 ("」的插件窗口；改动参数后可直接试听这段选区"));
}

void MainComponent::slotMenu (int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= 6) return;
    auto& slot = current.slots[slotIndex];

    juce::PopupMenu menu;
    themeMenu (menu);
    const bool loaded = ! slot.identifier.isEmpty();
    if (loaded)
    {
        menu.addSectionHeader (juce::String::fromUTF8 ("槽 ") + juce::String (slotIndex + 1)
                               + juce::String::fromUTF8 (" · ") + slot.name);
        menu.addItem (1, juce::String::fromUTF8 ("显示插件界面"));
        menu.addItem (2, juce::String::fromUTF8 ("更换插件…"));
        menu.addSeparator();
        menu.addItem (3, juce::String::fromUTF8 ("清空这个槽"));
    }
    else
    {
        menu.addItem (4, juce::String::fromUTF8 ("加载插件…"));
    }

    juce::Component::SafePointer<MainComponent> safeThis (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&slotButtons[slotIndex]),
        [safeThis, slotIndex] (int r)
        {
            if (safeThis == nullptr || r == 0) return;

            if (r == 1) { safeThis->showSlotWindow (slotIndex); return; }
            if (r == 2 || r == 4)
            {
                if (safeThis->busy.load()) return;
                if (safeThis->pluginsScanning.load())
                {
                    safeThis->pendingChooserSlot = slotIndex;
                    safeThis->setStatus (juce::String::fromUTF8 ("插件正在扫描，完成后会自动弹出选择列表…"));
                    return;
                }
                if (r == 4 && safeThis->selFirst < 0)
                {
                    safeThis->showNoSelectionNotice();
                    return;
                }
                safeThis->showPluginChooser (slotIndex);
                return;
            }

            // 清空该槽：先停试听，再关窗释放实例
            safeThis->clearSlot (slotIndex);
        });
}

//==============================================================================
juce::File MainComponent::getAppDataDir()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("VoxMoments");
}

juce::File MainComponent::getPluginListFile()     { return getAppDataDir().getChildFile ("KnownPlugins.xml"); }
juce::File MainComponent::getScanPathsFile()      { return getAppDataDir().getChildFile ("ScanPaths.txt"); }
juce::File MainComponent::getDeadMansPedalFile()  { return getAppDataDir().getChildFile ("PluginScanInProgress.txt"); }
juce::File MainComponent::getMcpPortFile()        { return getAppDataDir().getChildFile ("mcp.txt"); }

juce::StringArray MainComponent::getScanPaths()
{
    juce::StringArray result;

    if (const auto f = getScanPathsFile(); f.existsAsFile())
        for (const auto& line : juce::StringArray::fromLines (f.loadFileAsString()))
            if (line.trim().isNotEmpty())
                result.addIfNotAlreadyThere (line.trim());

    if (! result.isEmpty()) return result;

    // 默认路径：各格式自带的默认位置 + Windows 公共 VST3 目录 + 用户 VST3 目录
    for (auto* format : pluginFormatManager.getFormats())
    {
        const auto defaults = format->getDefaultLocationsToSearch();
        for (int i = 0; i < defaults.getNumPaths(); ++i)
            if (defaults[i].isDirectory())
                result.addIfNotAlreadyThere (defaults[i].getFullPathName());
    }

    const juce::StringArray commonRoots = {
        juce::SystemStats::getEnvironmentVariable ("CommonProgramFiles",      "C:\\Program Files\\Common Files"),
        juce::SystemStats::getEnvironmentVariable ("CommonProgramFiles(x86)", "C:\\Program Files (x86)\\Common Files"),
        juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getFullPathName(),
    };
    for (const auto& root : commonRoots)
    {
        const auto dir = juce::File (root).getChildFile ("VST3");
        if (dir.isDirectory()) result.addIfNotAlreadyThere (dir.getFullPathName());
    }

    return result;
}

void MainComponent::loadPluginList()
{
    knownPluginList.clear();
    if (auto xml = juce::XmlDocument::parse (getPluginListFile()))
        knownPluginList.recreateFromXml (*xml);
}

bool MainComponent::savePluginList()
{
    if (selfTestRun) return true;   // 自检进程不得覆盖用户生产 KnownPlugins.xml
    getAppDataDir().createDirectory();
    auto xml = knownPluginList.createXml();
    if (xml == nullptr) return false;

    const auto target = getPluginListFile();
    const auto tmp    = target.withFileExtension ("tmp");
    return xml->writeTo (tmp) && tmp.moveFileTo (target);
}

void MainComponent::scanPlugins (bool fullRescan)
{
    if (pluginsScanning.load())
    {
        setStatus (juce::String::fromUTF8 ("插件扫描正在进行中…"));
        return;
    }
    if (busy.load())
    {
        setStatus (juce::String::fromUTF8 ("请等待当前任务完成后再扫描插件"));
        return;
    }

    stopPlayback();
    pluginsScanning = true;
    const auto generation = ++scanGeneration;

    auto state = std::make_shared<ScanState>();
    auto list  = std::make_shared<juce::KnownPluginList>();
    scanState  = state;

    const bool persist   = ! selfTestRun;
    const auto paths     = getScanPaths();
    const auto listFile  = getPluginListFile();
    const auto pedalFile = persist
        ? getDeadMansPedalFile()
        : juce::File::getSpecialLocation (juce::File::tempDirectory)
              .getChildFile ("vm_selftest_scan_pedal_" + juce::String (generation) + ".txt");
    if (persist) getAppDataDir().createDirectory();

    // 增量：从现有缓存出发，未变化的文件直接跳过。
    // 全量重扫：旧缓存原样保留（快照写到旁路文件），只在扫完后整体替换；中途取消则与旧缓存合并。
    listBeforeFullRescan.reset();
    if (fullRescan)
    {
        if (persist) pedalFile.deleteFile();   // 清掉上次崩溃/失败记录，坏插件也重试
        listBeforeFullRescan = juce::XmlDocument::parse (listFile);
    }
    else if (auto xml = juce::XmlDocument::parse (listFile))
    {
        list->recreateFromXml (*xml);
    }
    const auto snapshotFile = fullRescan ? listFile.withFileExtension ("scanning.xml") : listFile;

    juce::Component::SafePointer<MainComponent> safeThis (this);
    scanOverlay = std::make_unique<ScanOverlay> (state, fullRescan,
        [safeThis] { if (safeThis != nullptr) safeThis->cancelScan(); },
        [safeThis, generation] { if (safeThis != nullptr && generation == safeThis->scanGeneration) safeThis->abortScan(); });
    addAndMakeVisible (scanOverlay.get());
    scanOverlay->setBounds (getLocalBounds());
    scanOverlay->toFront (false);

    setStatus (juce::String::fromUTF8 (fullRescan ? "正在重新扫描插件…（在后台进行，可继续做别的）"
                                                  : "正在扫描插件…（在后台进行，可继续做别的）"));

    scanThread = std::thread ([state, list, paths, snapshotFile, pedalFile, safeThis, generation, fullRescan, persist]
    {
        struct Flag
        {
            std::shared_ptr<ScanState> s;
            ~Flag() { s->finished.store (true); }
        } flag { state };

        try
        {
            // 格式管理器为线程私有：即使线程被放弃，也不会碰界面线程的对象
            juce::AudioPluginFormatManager formats;
            juce::addDefaultFormatsToManager (formats);

            juce::FileSearchPath searchPath;
            for (const auto& p : paths)
                if (juce::File (p).isDirectory()) searchPath.add (p);

            // 每扫完一个文件就落盘一次快照：用 ioLock 串行化并与 abandoned 原子配合，
            // 避免被放弃的分离线程与主线程 abortScan 并发写同一 .tmp/.xml。
            auto snapshot = [&]
            {
                if (! persist) return;
                std::lock_guard<std::mutex> iol (state->ioLock);
                if (state->abandoned.load()) return;
                list->sort (juce::KnownPluginList::sortAlphabetically, true);
                if (auto xml = list->createXml())
                {
                    const auto tmp = snapshotFile.withFileExtension ("tmp");
                    if (xml->writeTo (tmp)) tmp.moveFileTo (snapshotFile);
                }
            };

            for (auto* format : formats.getFormats())
            {
                if (dynamic_cast<juce::VST3PluginFormat*> (format) == nullptr) continue;

                {
                    // 为本次扫描使用独立 pedal 文件（避免被放弃线程事后覆盖主黑名单文件），
                    // 正常结束再把新发现的失败项并回 pedalFile。
                    const auto runPedal = pedalFile.getSiblingFile (
                        pedalFile.getFileNameWithoutExtension() + "_run_" + juce::String (generation) + ".txt");
                    if (pedalFile.existsAsFile()) pedalFile.copyFileTo (runPedal);

                    juce::PluginDirectoryScanner scanner (*list, *format, searchPath, true, runPedal);
                    juce::String next;
                    int scannedSinceSnap = 0;
                    double lastSnapMs = juce::Time::getMillisecondCounterHiRes();
                    while (! state->cancelRequested.load() && ! state->abandoned.load())
                    {
                        {
                            std::lock_guard<std::mutex> l (state->lock);
                            state->currentFile = scanner.getNextPluginFileThatWillBeScanned().toStdString();
                        }
                        state->progress.store ((double) scanner.getProgress());

                        if (! scanner.scanNextFile (true, next)) break;
                        ++scannedSinceSnap;
                        const double nowMs = juce::Time::getMillisecondCounterHiRes();
                        // 节流落盘（每 16 个插件或每 2 秒一次，结束时再补一次），避免扫 250 个插件重写 250 遍 XML
                        if (scannedSinceSnap >= 16 || nowMs - lastSnapMs >= 2000.0)
                        {
                            snapshot();
                            scannedSinceSnap = 0;
                            lastSnapMs = nowMs;
                        }
                    }

                    // 只有未被放弃才同步 pedal 并清理临时 runPedal
                    if (persist && ! state->abandoned.load())
                    {
                        std::lock_guard<std::mutex> iol (state->ioLock);
                        if (! state->abandoned.load() && runPedal.existsAsFile())
                            runPedal.moveFileTo (pedalFile);
                    }
                    else
                    {
                        runPedal.deleteFile();
                    }
                }

                snapshot();
                if (state->cancelRequested.load() || state->abandoned.load()) break;
            }
            state->progress.store (1.0);
        }
        catch (...) {}

        if (state->abandoned.load()) return;

        juce::MessageManager::callAsync ([safeThis, list, state, generation, fullRescan]
        {
            if (safeThis == nullptr || generation != safeThis->scanGeneration) return;
            safeThis->finishScan (list, state->cancelRequested.load(), fullRescan);
        });
    });
}

void MainComponent::cancelScanAndWait()
{
    if (scanState != nullptr) scanState->cancelRequested = true;

    if (scanThread.joinable())
    {
        for (int i = 0; i < 500 && scanState != nullptr && ! scanState->finished.load(); ++i)
            juce::Thread::sleep (10);

        if (scanState != nullptr && scanState->finished.load())
            scanThread.join();
        else
        {
            // 分离前必须先置 abandoned=true 并拿到 ioLock，确保分离线程退出停机阶段
            // 绝不再写 KnownPlugins.xml 或投递 callAsync。
            if (scanState != nullptr)
            {
                std::lock_guard<std::mutex> iol (scanState->ioLock);
                scanState->abandoned = true;
            }
            scanThread.detach();
        }
    }
    scanState.reset();
    scanOverlay.reset();
}

void MainComponent::cancelScan()
{
    if (scanState == nullptr || scanState->cancelRequested.load()) return;
    scanState->cancelRequested = true;
    setStatus (juce::String::fromUTF8 ("正在取消扫描…已找到的插件会保留"));
}

void MainComponent::abortScan()
{
    // 取消后 4 秒线程仍卡在某个插件里：在 ioLock 下置 abandoned=true（与快照落盘互斥），
    // 再分离线程并把该插件拉黑。
    juce::String stuck;
    if (scanState != nullptr)
    {
        {
            std::lock_guard<std::mutex> iol (scanState->ioLock);
            scanState->abandoned = true;
        }
        std::lock_guard<std::mutex> l (scanState->lock);
        stuck = juce::String::fromUTF8 (scanState->currentFile.c_str());
    }
    ++scanGeneration;
    if (scanThread.joinable()) scanThread.detach();
    scanState.reset();
    pluginsScanning = false;
    scanOverlay.reset();

    const auto snapshotFile = getPluginListFile().withFileExtension ("scanning.xml");
    if (listBeforeFullRescan != nullptr)
    {
        // 全量重扫被中止：旧缓存为主，合并旁路快照里已扫到的部分
        knownPluginList.clear();
        knownPluginList.recreateFromXml (*listBeforeFullRescan);
        listBeforeFullRescan.reset();
        if (auto snap = juce::XmlDocument::parse (snapshotFile))
        {
            juce::KnownPluginList partial;
            partial.recreateFromXml (*snap);
            for (const auto& t : partial.getTypes())          knownPluginList.addType (t);
            for (const auto& b : partial.getBlacklistedFiles()) knownPluginList.addToBlacklist (b);
        }
        if (! selfTestRun) snapshotFile.deleteFile();
    }
    else
    {
        loadPluginList();   // 读回线程期间落盘的快照（增量扫描的快照本身包含旧缓存）
    }

    if (stuck.isNotEmpty())
    {
        knownPluginList.addToBlacklist (stuck);
        if (! selfTestRun) getDeadMansPedalFile().appendText (stuck + "\n");
    }
    savePluginList();

    const auto stuckName = stuck.isEmpty() ? juce::String() : juce::File (stuck).getFileName();
    setStatus (juce::String::fromUTF8 ("扫描已中止：插件「") + stuckName
               + juce::String::fromUTF8 ("」无响应，已跳过。共记录 ")
               + juce::String (knownPluginList.getNumTypes())
               + juce::String::fromUTF8 (" 个插件（可用「插件 › 全部重新扫描」再试）"));
    openPendingChooser();
}

void MainComponent::finishScan (const std::shared_ptr<juce::KnownPluginList>& list, bool cancelled,
                                bool fullRescan)
{
    if (scanThread.joinable()) scanThread.join();   // 线程在 callAsync 之后即结束
    pluginsScanning = false;
    scanState.reset();
    scanOverlay.reset();

    knownPluginList.clear();
    if (auto xml = list->createXml())
        knownPluginList.recreateFromXml (*xml);

    if (fullRescan)
    {
        if (cancelled && listBeforeFullRescan != nullptr)
        {
            // 取消的全量重扫：旧缓存不能丢，与已扫到的结果合并
            juce::KnownPluginList merged;
            merged.recreateFromXml (*listBeforeFullRescan);
            for (const auto& t : knownPluginList.getTypes())          merged.addType (t);
            for (const auto& b : knownPluginList.getBlacklistedFiles()) merged.addToBlacklist (b);
            knownPluginList.clear();
            if (auto mx = merged.createXml())
                knownPluginList.recreateFromXml (*mx);
        }
        listBeforeFullRescan.reset();
        getPluginListFile().withFileExtension ("scanning.xml").deleteFile();
    }
    savePluginList();

    const int n   = knownPluginList.getNumTypes();
    const int bad = knownPluginList.getBlacklistedFiles().size();
    if (quitAfterScan)
    {
        setStatus (juce::String::fromUTF8 ("[命令行扫描] 插件 ") + juce::String (n)
                   + juce::String::fromUTF8 (" 个，无法打开 ") + juce::String (bad));
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
        return;
    }

    if (n == 0)
        setStatus (juce::String::fromUTF8 ("未找到插件。请确认插件已安装，或用菜单「插件 › 添加扫描文件夹」后重新扫描"));
    else if (cancelled)
        setStatus (juce::String::fromUTF8 ("扫描已取消：已记录 ") + juce::String (n) + juce::String::fromUTF8 (" 个插件"));
    else
        setStatus (juce::String::fromUTF8 ("插件扫描完成：共 ") + juce::String (n)
                   + (bad > 0 ? juce::String::fromUTF8 (" 个（另有 ") + juce::String (bad)
                                + juce::String::fromUTF8 (" 个无法打开，已跳过）")
                              : juce::String())
                   + juce::String::fromUTF8 ("。点槽位即可选择加载"));

    openPendingChooser();
}

void MainComponent::openPendingChooser()
{
    if (pendingChooserSlot < 0) return;
    const int slot = pendingChooserSlot;
    pendingChooserSlot = -1;

    // 一个插件都没扫到：别再调 showPluginChooser（它会再次触发扫描，形成反复重扫）
    if (knownPluginList.getTypes().isEmpty())
    {
        setStatus (juce::String::fromUTF8 ("未找到可用的插件，槽 ") + juce::String (slot + 1)
                   + juce::String::fromUTF8 (" 暂时无法加载。可用菜单「插件 › 全部重新扫描」再试"));
        return;
    }

    // 扫描期间点的槽位：没有选区就没法确定“插件作用在哪一段”，给出明确引导而不是静默丢弃
    if (selFirst < 0)
    {
        setStatus (statusLabel.getText()
                   + juce::String::fromUTF8 (" · 请先点选一段词，再点槽 ") + juce::String (slot + 1)
                   + juce::String::fromUTF8 (" 加载插件"));
        return;
    }

    showPluginChooser (slot);
}

void MainComponent::addScanFolder()
{
    folderChooser = std::make_unique<juce::FileChooser> (
        juce::String::fromUTF8 ("选择要扫描的插件文件夹"), juce::File {}, "*");

    juce::Component::SafePointer<MainComponent> safeThis (this);
    folderChooser->launchAsync (
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
        [safeThis] (const juce::FileChooser& fc)
        {
            if (safeThis == nullptr) return;
            const auto result = fc.getResult();
            if (result.isDirectory())
            {
                auto paths = safeThis->getScanPaths();
                if (paths.contains (result.getFullPathName()))
                    safeThis->setStatus (juce::String::fromUTF8 ("该文件夹已在扫描路径中：") + result.getFullPathName());
                else
                {
                    paths.add (result.getFullPathName());
                    safeThis->getAppDataDir().createDirectory();
                    safeThis->getScanPathsFile().replaceWithText (paths.joinIntoString ("\n"));
                    safeThis->setStatus (juce::String::fromUTF8 ("已添加扫描文件夹：") + result.getFullPathName()
                                         + juce::String::fromUTF8 ("，正在重新扫描…"));
                    safeThis->scanPlugins (false);
                }
            }
            safeThis->folderChooser.reset();
        });
}

void MainComponent::resetScanPaths()
{
    getScanPathsFile().deleteFile();
    setStatus (juce::String::fromUTF8 ("已恢复默认扫描路径：") + getScanPaths().joinIntoString (" ; "));
}

void MainComponent::showScanPaths()
{
    juce::AlertWindow::showMessageBoxAsync (
        juce::MessageBoxIconType::InfoIcon,
        juce::String::fromUTF8 ("当前插件扫描路径"),
        juce::String::fromUTF8 ("每行一个文件夹，扫描时包含子目录：\n\n")
            + getScanPaths().joinIntoString ("\n"),
        juce::String::fromUTF8 ("确定"),
        this);   // 关联组件：对话框取本组件 LookAndFeel，配色与主界面一致
}

void MainComponent::showPluginChooser (int slotIndex)
{
    if (pluginChooser != nullptr || busy.load()) return;

    const auto types = knownPluginList.getTypes();
    if (types.isEmpty())
    {
        setStatus (juce::String::fromUTF8 ("还没有可用的插件，正在扫描…完成后会自动弹出选择列表"));
        pendingChooserSlot = slotIndex;
        if (! pluginsScanning.load()) scanPlugins (knownPluginList.getBlacklistedFiles().isEmpty());
        return;
    }

    pluginChooser = std::make_unique<PluginChooser> (types, slotIndex, current.slots[slotIndex].identifier);
    addAndMakeVisible (pluginChooser.get());
    pluginChooser->setBounds (getLocalBounds());
    pluginChooser->toFront (false);

    juce::Component::SafePointer<MainComponent> safeThis (this);
    pluginChooser->enterModalState (true, juce::ModalCallbackFunction::create (
        [safeThis, slotIndex] (int result)
        {
            if (safeThis != nullptr) safeThis->pluginChosen (slotIndex, result);
        }), false);
}

bool MainComponent::installPluginInSlot (int slotIndex, const juce::PluginDescription& desc,
                                         bool openWindow, juce::String& error)
{
    if (slotIndex < 0 || slotIndex >= 6)
    {
        error = juce::String::fromUTF8 ("槽位须为 1..6");
        return false;
    }

    stopPlayback();
    auto& slot = current.slots[(size_t) slotIndex];
    resetSlot (slot, true);
    invalidateChainLink();

    const double outRate = getDeviceSampleRate();
    const int devBlock   = getDeviceBlockSize();
    const juce::String wantId = desc.createIdentifierString();

    auto instance = takeRetiredInstance (wantId);
    const bool reused = (instance != nullptr);
    if (! reused)
        instance = pluginFormatManager.createPluginInstance (desc, outRate, devBlock, error);

    if (instance == nullptr)
    {
        updateSlotButtonText (slotIndex);
        return false;
    }

    instance->enableAllBuses();
    instance->setPlayConfigDetails (2, 2, outRate, devBlock);
    instance->prepareToPlay (outRate, devBlock);

    if (! reused)
    {
        if (defaultPluginStates.find (wantId) == defaultPluginStates.end())
        {
            juce::MemoryBlock def;
            instance->getStateInformation (def);
            if (def.getSize() > 0) defaultPluginStates[wantId] = std::move (def);
        }
    }
    else if (const auto it = defaultPluginStates.find (wantId);
             it != defaultPluginStates.end() && it->second.getSize() > 0)
    {
        instance->setStateInformation (it->second.getData(), (int) it->second.getSize());
    }

    slot.instance   = std::move (instance);
    slot.name       = desc.name;
    slot.identifier = wantId;
    slot.bypassed   = false;
    updateSlotButtonText (slotIndex);
    if (openWindow) showSlotWindow (slotIndex);
    return true;
}

void MainComponent::pluginChosen (int slotIndex, int result)
{
    juce::PluginDescription desc;
    if (result == 1 && pluginChooser != nullptr)
        if (auto d = pluginChooser->getChosenType())
            desc = *d;

    if (pluginChooser != nullptr)
    {
        removeChildComponent (pluginChooser.get());
        pluginChooser.reset();
    }

    if (desc.name.isEmpty())
    {
        setStatus (juce::String::fromUTF8 ("已取消加载"));
        return;
    }

    setStatus (juce::String::fromUTF8 ("正在加载：") + desc.name + juce::String::fromUTF8 (" …"));
    juce::String error;
    if (! installPluginInSlot (slotIndex, desc, true, error))
    {
        setStatus (juce::String::fromUTF8 ("插件加载失败：") + desc.name
                   + juce::String::fromUTF8 (" — ") + error);
        return;
    }

    setStatus (juce::String::fromUTF8 ("槽 ") + juce::String (slotIndex + 1)
               + juce::String::fromUTF8 (" 已加载：") + desc.name
               + juce::String::fromUTF8 (" — 插件界面在独立窗口里，改完直接点选区试听"));
}

void MainComponent::updateSlotButtonText (int i)
{
    const auto& s = current.slots[i];
    const bool loaded = s.identifier.isNotEmpty();
    auto& btn = slotButtons[i];
    const juce::String num = juce::String (i + 1).paddedLeft ('0', 2);
    btn.setButtonText (loaded
        ? num + juce::String::fromUTF8 (" · ") + s.name
        : juce::String::fromUTF8 ("＋ 槽 ") + num + juce::String::fromUTF8 (" · 点击加载插件"));
    btn.getProperties().set ("vmSlotActive", loaded);
    btn.getProperties().set ("vmSlotBypassed", s.bypassed);
    btn.setColour (juce::TextButton::buttonColourId,
                   loaded ? Theme::elevated : Theme::surface);
    // 已加载槽亮白醒目，空槽柔和灰银，禁用态压暗
    btn.setColour (juce::TextButton::textColourOffId,
                   ! loaded ? Theme::textSecondary : (s.bypassed ? Theme::textMuted : Theme::textPrimary));
    btn.setTooltip (loaded
        ? (s.bypassed
             ? juce::String::fromUTF8 ("已临时禁用：点左侧小开关恢复；右键更换或清空；按住 Ctrl 点击清空此槽")
             : juce::String::fromUTF8 ("点击打开插件界面；右键更换或清空；按住 Ctrl 点击清空此槽"))
        : juce::String::fromUTF8 ("点击加载插件；按住 Ctrl 点击清空此槽"));
    btn.repaint();

    auto& sw = bypassButtons[i];
    sw.setEnabled (loaded && s.instance != nullptr);   // 空槽没什么可禁用
    sw.setBypassed (s.bypassed);
    sw.setTooltip (s.bypassed
        ? juce::String::fromUTF8 ("已禁用：点击恢复这个插件")
        : juce::String::fromUTF8 ("点击临时禁用这个插件：参数保留，但不参与试听与「应用」"));
}

// 临时禁用 / 恢复某一槽：实例、参数、插件窗口全都不动，只是从链路里摘出来。
void MainComponent::toggleSlotBypass (int i)
{
    if (i < 0 || i >= 6) return;
    auto& s = current.slots[(size_t) i];
    if (s.instance == nullptr) return;

    s.bypassed = ! s.bypassed;

    // 立刻把这个状态写到当前机架对应的记录上（优先用 chainMoment*，保证子选区与单击态也能写回，
    // 且不破坏 chainMoment 关联，避免随后拖动电平/声像推子时写回失效）。
    if (chainMomentFirst >= 0 && chainMomentLast >= chainMomentFirst)
    {
        for (auto& m : moments)
            if (m.firstWord == chainMomentFirst && m.lastWord == chainMomentLast
                && m.slots[(size_t) i].identifier == s.identifier)
            {
                m.slots[(size_t) i].bypassed = s.bypassed;
                break;
            }
    }

    stopPlayback();          // 正在播的链路是按下那一刻定下来的，先停下免得听到旧声音
    updateSlotButtonText (i);
    repaint();

    setStatus (juce::String::fromUTF8 ("槽 ") + juce::String (i + 1)
               + juce::String::fromUTF8 (" · ") + s.name
               + (s.bypassed
                    ? juce::String::fromUTF8 (" 已临时禁用：参数保留，试听与「应用」都不算它")
                    : juce::String::fromUTF8 (" 已恢复")));
}

void MainComponent::refreshSlotButtons()
{
    for (int i = 0; i < 6; ++i) updateSlotButtonText (i);
}

void MainComponent::loadPluginForSlot (int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= 6) return;

    if (pluginsScanning.load())
    {
        pendingChooserSlot = slotIndex;
        setStatus (juce::String::fromUTF8 ("插件正在扫描，完成后会自动弹出选择列表…"));
        return;
    }

    // 已加载：左键直接打开这个插件的原生界面，不再绕一层菜单。
    // 换插件 / 清空改走右键菜单（见 CtrlClearSlotButton::onRightClick）；
    // 若状态异常（有 identifier 但没有实例）仍给菜单，避免点击毫无反应。
    if (current.slots[slotIndex].identifier.isNotEmpty())
    {
        if (current.slots[slotIndex].instance != nullptr)
            showSlotWindow (slotIndex);
        else
            slotMenu (slotIndex);
        return;
    }

    if (selFirst < 0)
    {
        showNoSelectionNotice();
        return;
    }

    selectionToMoment();
    showPluginChooser (slotIndex);
}

//==============================================================================
// 拖把手改了 selStart/selEnd 之后：按时间范围反推命中的词区间。
// 注意这里绝不回写 selStart/selEnd（不像 updateWaveSelection 那样锁回词边界），
// 这样把手可以自由停在任意时间点，选区不再只能按整词跳。
void MainComponent::updateWordRangeFromTime()
{
    if (words.empty() || selEnd <= selStart) return;
    preciseSelection = true;   // 时间由拉杆决定，selFirst/selLast 只是反推出来的粗略词区间

    int first = -1, last = -1;
    for (int i = 0; i < (int) words.size(); ++i)
    {
        const auto& w = words[(size_t) i];
        if (w.end <= selStart) continue;   // 完全在选区左侧
        if (w.start >= selEnd) break;      // 已经完全越过选区
        if (first < 0) first = i;
        last = i;
    }

    if (first < 0)   // 拖到没有词的空白处：清空旧词区间，避免把无关旧词与新时间错配
    {
        selFirst = selLast = -1;
        invalidateChainLink();
    }
    else
    {
        selFirst = first;
        selLast  = last;
    }

    // 词区间可能变了：把该段已应用的电平/声像与插件链一起读回，避免停留在上一段
    if (selFirst >= 0)
    {
        const int idx = findAppliedMomentFor (selFirst, selLast);
        if (idx >= 0)
        {
            current.gainDb = moments[(size_t) idx].gainDb;
            current.pan    = moments[(size_t) idx].pan;
        }
        restoreChainForSelection();
        syncGainPanControls();
    }

    const int wordCnt = (selFirst >= 0 && selLast >= selFirst) ? (selLast - selFirst + 1) : 0;
    setStatus (juce::String::fromUTF8("选区 ")
               + juce::String (selStart, 2) + "s – " + juce::String (selEnd, 2) + "s · "
               + juce::String (wordCnt) + juce::String::fromUTF8(" 词"));
    transcript.repaint();
}

// 把某段已应用记录的插件链回载到当前机架。
// 同款插件复用实例、只灌参数状态（几毫秒）；插件不同才重建实例。
// 该段没有插件（只调了电平/声像）时机架必须清空——否则上一段的插件会串进这段试听，
// 而导出只用该段记录，两者就不一致了。
MainComponent::ChainLoadResult MainComponent::loadMomentChainDetailed (const BakedMoment& m)
{
    ChainLoadResult res;
    bool need = false;
    for (int i = 0; i < 6 && ! need; ++i)
    {
        const auto& slot = current.slots[i];
        const auto& snap = m.slots[i];
        if (snap.identifier.isEmpty())
        {
            need = (! slot.identifier.isEmpty() || slot.instance != nullptr);
        }
        else if (slot.identifier != snap.identifier || slot.instance == nullptr || slot.bypassed != snap.bypassed)
        {
            need = true;
        }
        else
        {
            juce::MemoryBlock liveState;
            slot.instance->getStateInformation (liveState);
            need = (liveState != snap.state);
        }
    }
    if (! need) return res;

    res.changed = true;
    stopPlayback();

    const double outRate = getDeviceSampleRate();
    const int devBlock   = getDeviceBlockSize();
    juce::StringArray failures;

    for (int i = 0; i < 6; ++i)
    {
        auto& slot = current.slots[i];
        const auto& snap = m.slots[i];

        if (snap.identifier.isEmpty())
        {
            if (! slot.identifier.isEmpty() || slot.instance != nullptr)
            {
                resetSlot (slot, true);
                updateSlotButtonText (i);
            }
            continue;
        }

        if (slot.instance != nullptr && slot.identifier == snap.identifier)
        {
            if (snap.state.getSize() > 0)
                slot.instance->setStateInformation (snap.state.getData(),
                                                    (int) snap.state.getSize());
            slot.name     = snap.name;
            slot.state    = snap.state;
            slot.bypassed = snap.bypassed;
            updateSlotButtonText (i);
            continue;
        }

        resetSlot (slot, true);

        auto desc = knownPluginList.getTypeForIdentifierString (snap.identifier);
        if (desc == nullptr)
        {
            failures.addIfNotAlreadyThere (snap.name.isEmpty() ? snap.identifier : snap.name);
            updateSlotButtonText (i);
            continue;
        }

        juce::String error;
        auto instance = acquirePluginInstance (*desc, outRate, devBlock, error);
        if (instance == nullptr)
        {
            failures.addIfNotAlreadyThere (desc->name);
            updateSlotButtonText (i);
            continue;
        }

        instance->enableAllBuses();
        instance->setPlayConfigDetails (2, 2, outRate, devBlock);
        instance->prepareToPlay (outRate, devBlock);

        if (snap.state.getSize() > 0)
            instance->setStateInformation (snap.state.getData(), (int) snap.state.getSize());

        slot.instance   = std::move (instance);
        slot.name       = snap.name;
        slot.identifier = snap.identifier;
        slot.state      = snap.state;
        slot.bypassed   = snap.bypassed;
        updateSlotButtonText (i);
    }

    if (! failures.isEmpty())
    {
        res.allLoaded = false;
        res.warning = juce::String::fromUTF8 ("这一段用的插件没能加载：") + failures.joinIntoString ("、")
                    + juce::String::fromUTF8 ("（已跳过；导出时同样跳过）");
        setStatus (res.warning);
    }

    repaint();
    return res;
}

bool MainComponent::loadMomentChain (const BakedMoment& m)
{
    return loadMomentChainDetailed (m).changed;
}

juce::String MainComponent::describeAppliedMoment (const BakedMoment& m) const
{
    juce::StringArray names;
    for (const auto& s : m.slots)
        if (s.identifier.isNotEmpty())
            names.add ((s.name.isEmpty() ? s.identifier : s.name)
                       + (s.bypassed ? juce::String::fromUTF8 ("（已禁用）") : juce::String()));

    juce::String out = juce::String::fromUTF8 ("已应用词 ")
                     + juce::String (m.firstWord + 1) + juce::String::fromUTF8 ("–")
                     + juce::String (m.lastWord + 1) + juce::String::fromUTF8 ("：")
                     + (names.isEmpty() ? juce::String::fromUTF8 ("仅电平/声像")
                                        : names.joinIntoString (juce::String::fromUTF8 (" · ")));
    out += juce::String::fromUTF8 (" · 电平 ") + juce::String (m.gainDb, 1)
         + juce::String::fromUTF8 (" dB · 声像 ") + vmFormatPanLabel (m.pan);
    return out;
}

// 单击词 / 波形放光标；光标落在已应用段里时，把那一段的插件名与参数状态连同电平/
// 声像一起显示回机架，并把该段的选区（文字选区块 + 波形选区块，含拖过把手的精确时间）
// 一并读回。否则用户点回旧段只看到空槽、还得重新拖一遍范围才能再改效果。
juce::String MainComponent::restoreAppliedChainAtCaret (int wordIndex)
{
    if (wordIndex < 0 || wordIndex >= (int) words.size()) return {};

    const int idx = findAppliedMomentFor (wordIndex, wordIndex);
    if (idx < 0)
    {
        // 落到无记录的词时必须断开与上一段已应用记录的关联，
        // 否则随后拉电平/声像推子会静默篡改上一段已应用 Moment 的数值。
        invalidateChainLink();
        return juce::String::fromUTF8 ("此处没有已应用效果");
    }

    const auto& m = moments[(size_t) idx];
    loadMomentChain (m);   // 内部会比对槽位：没差异就不打断播放

    if (std::abs (current.gainDb - m.gainDb) > 1.0e-6f
        || std::abs (current.pan - m.pan) > 1.0e-6f)
    {
        current.gainDb = m.gainDb;
        current.pan    = m.pan;
        syncGainPanControls();
    }

    // 记的是那段记录的词区间，不是被点的那个词：推子改电平要靠它对上记录。
    chainMomentFirst  = m.firstWord;
    chainMomentLast   = m.lastWord;

    // 选区也一起读回：否则每次想改这段效果都得重新拖一遍范围。
    // 时间按记录原样恢复（可能是拖过把手的精确范围），不是退回词边界；
    // 之后用户重新选词会把 preciseSelection 置回 false，不会被这里卡住。
    if (selFirst != m.firstWord || selLast != m.lastWord
        || std::abs (selStart - m.start) > 1.0e-6
        || std::abs (selEnd   - m.end)   > 1.0e-6)
    {
        selFirst = m.firstWord;
        selLast  = m.lastWord;
        if (m.end > m.start)
        {
            selStart = m.start;
            selEnd   = m.end;
            preciseSelection = true;
        }
        else
        {
            preciseSelection = false;   // 记录里没有有效时间：回到按词边界算
        }
        updateWaveSelection ();   // 内部 repaint：波形那块选区跟着回来
    }
    return describeAppliedMoment (m);
}

int MainComponent::findAppliedMomentFor (int first, int last) const
{
    if (first < 0 || last < first) return -1;
    // 精确匹配优先：应用/粘贴留下的记录，选区一模一样时先认它。
    for (size_t i = 0; i < moments.size(); ++i)
        if (moments[i].firstWord == first && moments[i].lastWord == last)
            return (int) i;
    // 退化：点回一段多选区里的某个词（选区缩成单词），或选区与旧段有交集。
    // 这时按「相交」找回那一段，才能夺回已应用的插件链与电平/声像。
    for (size_t i = 0; i < moments.size(); ++i)
        if (moments[i].firstWord <= last && moments[i].lastWord >= first)
            return (int) i;
    return -1;
}

void MainComponent::restoreChainForSelection()
{
    if (selFirst < 0)
    {
        invalidateChainLink();
        return;
    }

    const int idx = findAppliedMomentFor (selFirst, selLast);
    // 切到无已应用记录的新选区时必须断开旧 chainMoment 关联，
    // 否则随后调电平/声像推子会按旧 chainMoment* 静默覆盖上一段记录！
    if (idx < 0)
    {
        invalidateChainLink();
        return;
    }

    const auto& rec = moments[(size_t) idx];

    // 交由 loadMomentChain 对比实时插件状态决定是否需要重灌（无差异则不打断播放）
    loadMomentChain (rec);
    chainMomentFirst = rec.firstWord;
    chainMomentLast  = rec.lastWord;
}

void MainComponent::selectionToMoment (bool restoreFromRecord)
{
    if (selFirst < 0 || selLast >= (int) words.size()) return;

    // 从选区进入的场合（点词、拖把手）：把该段已记录的电平/声像与插件链一起读回。
    // 「应用 / 粘贴」自己调用的那一次要传 false——否则会把用户刚调好、还没存下的
    // 参数用旧记录覆盖掉。
    if (restoreFromRecord)
    {
        const int idx = findAppliedMomentFor (selFirst, selLast);
        if (idx >= 0)
        {
            current.gainDb = moments[(size_t) idx].gainDb;
            current.pan    = moments[(size_t) idx].pan;
        }

        restoreChainForSelection();
    }

    updateWaveSelection();
    syncGainPanControls();
}

void MainComponent::syncGainPanControls()
{
    suppressGpCallback = true;
    levelSlider.setValue (current.gainDb, juce::dontSendNotification);
    panSlider.setValue   (current.pan,    juce::dontSendNotification);
    suppressGpCallback = false;

    levelLabel.setText (juce::String::fromUTF8 ("电平 ")
                            + juce::String (current.gainDb, 1) + " dB",
                        juce::dontSendNotification);
    panLabel.setText (juce::String::fromUTF8 ("声像 ") + vmFormatPanLabel (current.pan),
                      juce::dontSendNotification);
}

void MainComponent::gainPanChanged()
{
    if (suppressGpCallback) return;

    current.gainDb = (float) levelSlider.getValue();
    current.pan    = (float) panSlider.getValue();

    // 机架此刻代表哪一段已应用记录，就把改动写回那一条记录，导出与试听才一致。
    // 键用 chainMoment*（回载 / 应用时写好的「记录词区间」），不用选区：单击词只放
    // 光标时 selFirst 是 -1，只按选区精确匹配会把这次改动静默丢掉（试听变了、导出没变）。
    if (chainMomentFirst >= 0 && chainMomentLast >= chainMomentFirst)
        for (auto& m : moments)
            if (m.applied && m.firstWord == chainMomentFirst && m.lastWord == chainMomentLast)
            {
                m.gainDb = current.gainDb;
                m.pan    = current.pan;
                break;
            }

    // 播放中：实时把新值推进正在跑的试听源
    if (playing.load() && playbackSource != nullptr)
        playbackSource->setGainPan (current.gainDb, current.pan);

    syncGainPanControls();
}

void MainComponent::resetSection()
{
    // 「复位」：整份识别文档回到初始状态——不依赖选区，普通点击与 Ctrl 点击行为一致
    stopPlayback();

    // 1. 清空 6 个槽
    for (int i = 0; i < 6; ++i)
        resetSlot (current.slots[(size_t) i], true);

    // 2. 去掉识别文档的所有选区与所有已应用效果记录
    selFirst = selLast = -1;
    preciseSelection = false;
    selStart = selEnd   = 0.0;
    moments.clear();
    loopingMoment = -1;
    currentProjectFile = {};   // 已应用记录全清了，与原 .vmp 不再对应

    // 3. 电平 / 声像回中
    current.applied = false;
    current.gainDb  = 0.0f;
    current.pan     = 0.0f;
    invalidateChainLink();

    refreshSlotButtons();
    syncGainPanControls();
    transcript.repaint();
    repaint();

    setStatus (juce::String::fromUTF8 (
        "已复位：选区与已应用效果已清除 · 6 个槽清空 · 电平 0.0 dB · 声像居中"));
}

void MainComponent::updateWaveSelection()
{
    // 选词只能给一个大概范围；波形拉杆改过的 selStart/selEnd 才是最终精确选区，
    // 「应用 / 试听 / 导出」都必须用它，不能被词边界锁回去。
    if (! preciseSelection && selFirst >= 0 && selLast < (int) words.size())
    {
        selStart = words[(size_t) selFirst].start;
        selEnd   = words[(size_t) selLast].end;
    }
    repaint();
}

void MainComponent::applyMoment()
{
    if (selFirst < 0)
    {
        setStatus (juce::String::fromUTF8 ("请先选一段词"));
        return;
    }

    selectionToMoment (false);   // 不回读记录：要保存的正是当前机架上的调整

    // 只把参数状态存成快照供离线渲染；实例与窗口保持在线，方便继续试听与微调
    BakedMoment baked;
    baked.firstWord = selFirst;
    baked.lastWord  = selLast;
    baked.start     = selStart;
    baked.end       = selEnd;
    baked.applied   = true;
    baked.gainDb    = current.gainDb;
    baked.pan       = current.pan;

    for (int i = 0; i < 6; ++i)
    {
        auto& s = current.slots[i];
        baked.slots[i].name       = s.name;
        baked.slots[i].identifier = s.identifier;
        baked.slots[i].bypassed   = s.bypassed;   // 关掉不等于删掉：留着，只是渲染不算它
        baked.slots[i].state.reset();
        if (s.instance != nullptr)      s.instance->getStateInformation (baked.slots[i].state);
        else if (s.state.getSize() > 0) baked.slots[i].state = s.state;
    }

    // 同一段词再点一次「应用」= 更新这条记录，不重复添加
    bool replaced = false;
    for (auto& m : moments)
        if (m.firstWord == baked.firstWord && m.lastWord == baked.lastWord)
        {
            m = baked;
            replaced = true;
            break;
        }
    if (! replaced) moments.push_back (baked);

    current.applied = true;

    // 机架此刻就等于这条记录：记下对应关系，并同步槽位状态缓存，
    // 下次切回这一段时能判断出“参数没变”，不必重复灌状态
    chainMomentFirst = baked.firstWord;
    chainMomentLast  = baked.lastWord;
    for (int i = 0; i < 6; ++i)
        current.slots[i].state = baked.slots[i].state;   // 此刻机架就等于这条记录（含禁用标记）

    refreshSlotButtons();
    transcript.repaint();
    repaint();

    setStatus (juce::String::fromUTF8 ("已应用这段的效果链（共 ") + juce::String (moments.size())
               + juce::String::fromUTF8 (" 段）；插件链保持在线，点波形播放键就能听到处理后的声音"));
}

void MainComponent::removeMoment()
{
    // 「移除」的目标段：优先用当前选区；没有选区（单击只放光标，selFirst 为 -1）时，
    // 退化为「光标所在的那一段已应用效果」。否则用户点回旧段再按移除会毫无反应。
    int targetIndex = -1;
    if (selFirst >= 0 && selLast >= selFirst)
        targetIndex = findAppliedMomentFor (selFirst, selLast);
    else if (caretWord >= 0)
        targetIndex = findAppliedMomentFor (caretWord, caretWord);

    // 既没选区、光标也不在任何已应用段里：此时若机架里还有东西（槽位有插件，
    // 或电平/声像偏离零位），「移除」仍然要起作用——清空机架并把电平/声像归零，
    // 只是不删任何已应用记录。真正什么都不动的情况，是机架本来就是空的。
    bool rackHasContent = std::abs (current.gainDb) > 1.0e-6f
                       || std::abs (current.pan)    > 1.0e-6f;
    if (! rackHasContent)
        for (int i = 0; i < 6; ++i)
            if (current.slots[i].instance != nullptr || ! current.slots[i].identifier.isEmpty())
            { rackHasContent = true; break; }

    if (targetIndex < 0 && (selFirst < 0 || selLast < selFirst) && ! rackHasContent)
    {
        if (caretWord >= 0 || ! words.empty())
            setStatus (juce::String::fromUTF8 ("此处没有已应用效果，插槽也是空的，无需清除"));
        return;
    }

    stopPlayback();

    // 记录选中的是哪一段（无选区时取光标所在段），移除后把光标留在原处，
    // 方便紧接着再选别的段，不会跳走。
    const int keptCaret = caretWord;

    for (int i = 0; i < 6; ++i)
        resetSlot (current.slots[(size_t) i], true);

// 同时删掉这一段词已应用的记录（波形色条与词着色一起消失）
    int removed = 0;
    if (targetIndex >= 0 && targetIndex < (int) moments.size())
    {
        const int f = moments[(size_t) targetIndex].firstWord;
        const int l = moments[(size_t) targetIndex].lastWord;
        // 武装态按段身份追踪：删除前记下原武装段之前的被删元素数，精确重定位 loopingMoment
        const bool hadArmed = loopingMoment >= 0 && loopingMoment < (int) moments.size();
        bool armedRemoved = false;
        int removedBeforeArmed = 0;
        for (int i = 0; i < (int) moments.size(); ++i)
        {
            if (moments[(size_t) i].firstWord == f && moments[(size_t) i].lastWord == l)
            {
                if (hadArmed && i == loopingMoment) armedRemoved = true;
                else if (hadArmed && i < loopingMoment) ++removedBeforeArmed;
            }
        }
        moments.erase (std::remove_if (moments.begin(), moments.end(),
                                       [f, l] (const BakedMoment& m)
                                       { return m.firstWord == f && m.lastWord == l; }),
                       moments.end());
        removed = 1;
        if (! hadArmed || armedRemoved)
            loopingMoment = -1;
        else
            loopingMoment -= removedBeforeArmed;
        if (loopingMoment >= (int) moments.size())
            loopingMoment = -1;
    }

    current.applied = false;
    current.gainDb  = 0.0f;
    current.pan     = 0.0f;
    selFirst = selLast = -1;  // 移除后不再保留选区，避免下次误删同一段
    preciseSelection = false;
    selStart = selEnd = 0.0;
    if (keptCaret >= 0) caretWord = keptCaret;
    invalidateChainLink();   // 机架已清空，不再对应任何一段
    syncGainPanControls();
    refreshSlotButtons();
    transcript.repaint();
    repaint();
    setStatus (removed > 0
               ? juce::String::fromUTF8 ("已清除该段的效果链，剩 ")
                     + juce::String (moments.size()) + juce::String::fromUTF8 (" 段")
               : juce::String::fromUTF8 ("当前机架已清空；此处没有已应用的记录"));
}

//==============================================================================
void MainComponent::setStatus (const juce::String& text)
{
    statusLabel.setText (text, juce::dontSendNotification);
}

void MainComponent::showAbout()
{
    juce::AlertWindow::showMessageBoxAsync (
        juce::MessageBoxIconType::InfoIcon,
        juce::String::fromUTF8 ("关于 VoxMoments"),
#ifdef VM_CPU_ONLY
        juce::String::fromUTF8 ("VoxMoments 0.1.0（CPU 版）\n\n逐词音频效果处理宿主\n"
                                "导入一条角色干声，用本地 SenseVoice-Small（纯 CPU）得到词级时间戳，\n"
                                "选中词后加载本机插件处理，最后整轨导出。\n\n"
                                "插件扫描：首次启动自动扫描；工具栏「插件」按钮可重新扫描、添加扫描文件夹。"),
#else
        juce::String::fromUTF8 ("VoxMoments 0.1.0\n\n逐词音频效果处理宿主\n"
                                "导入一条角色干声，用本地 Qwen3-ASR 得到词级时间戳，\n"
                                "选中词后加载本机插件处理，最后整轨导出。\n\n"
                                "插件扫描：首次启动自动扫描；工具栏「插件」按钮可重新扫描、添加扫描文件夹。"),
#endif
        juce::String::fromUTF8 ("确定"),
        this);   // 关联组件：对话框取本组件 LookAndFeel，配色与主界面一致
}

//==============================================================================
// MCP：按名称给槽装插件（非交互）。替换该槽原有插件；退休池纪律与 clearSlot 一致：
// 释放走 releaseSlot(s, true)（实例进池不 delete），装载走 acquirePluginInstance
// （优先复用池里同款）——iZotope 这类插件反复 create/destroy 会崩，必须守这套。
bool MainComponent::loadPluginByName (int slotIndex, const juce::String& keyword, juce::String& error)
{
    if (busy.load())                     { error = juce::String::fromUTF8 ("应用正忙（识别/导出进行中），等 busy=false 再装插件"); return false; }
    if (slotIndex < 0 || slotIndex >= 6) { error = juce::String::fromUTF8 ("槽位须为 1..6"); return false; }
    if (pluginsScanning.load())          { error = juce::String::fromUTF8 ("插件正在扫描，等扫描完成（get_state.pluginsScanning=false）再装"); return false; }
    if (keyword.trim().isEmpty())        { error = juce::String::fromUTF8 ("缺少插件名关键字"); return false; }
    if (knownPluginList.getNumTypes() == 0)
    {
        error = juce::String::fromUTF8 ("还没有插件清单：先调 scan_plugins，等 pluginsScanning=false 再重试");
        return false;
    }

    // 坑：JUCE 9 KnownPluginList::getTypes() 是按值返回 Array——只许在循环里用引用，
    // 把 &t 存到循环外就是悬垂指针（ucrtbase 0xC0000005 就是这么来的），这里直接拷一份。
    juce::PluginDescription found;
    bool haveFound = false;
    for (const auto& t : knownPluginList.getTypes())
        if (t.name.containsIgnoreCase (keyword)) { found = t; haveFound = true; break; }
    if (! haveFound)
    {
        error = juce::String::fromUTF8 ("已扫描插件里没有名字含「") + keyword
              + juce::String::fromUTF8 ("」的；可用 scan_plugins(full=true) 全量重扫后再试");
        return false;
    }

    juce::String err;
    if (! installPluginInSlot (slotIndex, found, false, err))
    {
        error = juce::String::fromUTF8 ("插件实例创建失败：") + err;
        return false;
    }

    setStatus (juce::String::fromUTF8 ("槽 ") + juce::String (slotIndex + 1)
               + juce::String::fromUTF8 (" 已装载 · ") + current.slots[(size_t) slotIndex].name);
    return true;
}

