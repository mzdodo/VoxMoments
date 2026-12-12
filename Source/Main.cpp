#include <JuceHeader.h>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <dwmapi.h>
#endif

#include "MainComponent.h"

//==============================================================================
// 自绘标题栏：深色圆角 + 细线矢量图标（问号 / 最小化 / 最大化 / 关闭）。
// 拖动由鼠标事件处理，缩放保留 JUCE 右下角，行为与原生窗口一致。
class TitleBarComponent : public juce::Component
{
public:
    TitleBarComponent (std::function<void()> onHelpIn, juce::Image iconIn)
        : onHelp (std::move (onHelpIn)), appIcon (std::move (iconIn))
    {
        setMouseCursor (juce::MouseCursor::DraggingHandCursor);
    }

    void paint (juce::Graphics& g) override
    {
        // 钛金石墨统一顶栏：标题栏与下方工具栏共享 toolbarBg，融为一体
        g.fillAll (Theme::toolbarBg);

        // 左侧：程序图标 + 程序名 + 精致金色版本微标
        if (appIcon.isValid())
            g.drawImage (appIcon, juce::Rectangle<float> (12.0f, 6.0f, 24.0f, 24.0f));
        g.setColour (Theme::textPrimary);
        g.setFont (vmUiFont (13.5f, true));
        g.drawText ("VoxMoments", 44, 0, 120, getHeight(),
                    juce::Justification::centredLeft);

        for (int i = 0; i < 4; ++i)
        {
            const auto r = buttonRect (i);
            const bool active = (i == hovered) || (i == pressed);

            if (active)
            {
                const juce::Colour tint = (i == 3) ? juce::Colour (0xffdc4c4c) : Theme::hoverGlow;
                juce::ColourGradient grad (tint.withAlpha (i == 3 ? 0.42f : 0.28f),
                                           (float) r.getCentreX(), (float) r.getY() + 1.0f,
                                           tint.withAlpha (0.0f),
                                           (float) r.getCentreX(), (float) r.getBottom(), true);
                g.setGradientFill (grad);
                g.fillRoundedRectangle (r.toFloat().reduced (2.0f, 3.0f), 6.0f);
            }

            const float cx = (float) r.getCentreX();
            const float cy = (float) r.getCentreY();
            g.setColour (active ? Theme::textPrimary : Theme::textSecondary);

            switch (i)
            {
                case 0: // 问号：细线圆圈 + ?
                    g.drawEllipse (cx - 8.0f, cy - 8.0f, 16.0f, 16.0f, 1.3f);
                    g.setFont (vmUiFont (12.0f));
                    g.drawText ("?", r, juce::Justification::centred);
                    break;
                case 1: // 最小化：一条横线
                    g.drawLine (cx - 6.0f, cy, cx + 6.0f, cy, 1.3f);
                    break;
                case 2: // 最大化：方框；已最大化时画「还原」双框
                    if (maximised)
                    {
                        g.drawRect (cx - 4.0f, cy - 7.0f, 10.0f, 10.0f, 1.3f);
                        g.drawLine (cx - 7.0f, cy - 4.0f, cx - 7.0f, cy + 7.0f, 1.3f);
                        g.drawLine (cx - 7.0f, cy + 7.0f, cx + 4.0f, cy + 7.0f, 1.3f);
                    }
                    else
                    {
                        g.drawRect (cx - 6.0f, cy - 6.0f, 12.0f, 12.0f, 1.3f);
                    }
                    break;
                case 3: // 关闭：交叉线
                    g.drawLine (cx - 6.0f, cy - 6.0f, cx + 6.0f, cy + 6.0f, 1.3f);
                    g.drawLine (cx + 6.0f, cy - 6.0f, cx - 6.0f, cy + 6.0f, 1.3f);
                    break;
                default:
                    break;
            }
        }
    }

    void resized() override
    {
        const int w = 40;
        const int h = getHeight();
        int x = getWidth() - 6;
        for (int i = 3; i >= 0; --i)
        {
            x -= w;
            buttons[i] = juce::Rectangle<int> (x, 0, w, h);
            x -= 2;
        }
    }

    void mouseMove (const juce::MouseEvent& e) override { updateHover (e); }

    void mouseExit (const juce::MouseEvent&) override
    {
        hovered = -1;
        repaint();
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        const int b = hitTest (e.getPosition());
        if (b >= 0)
        {
            pressed = b;
            repaint();
            return;
        }

        // 不用 WM_NCLBUTTONDOWN：它会进入系统模态拖动循环，JUCE 拖动测试拿不到 mouseMove。
        dragging = true;
        dragStartScreen = e.getScreenPosition();
        dragStartWindow = getTopLevelComponent()->getScreenPosition();
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! dragging) return;
        if (maximised)
        {
            maximised = false;
            repaint();
        }
        const auto delta = e.getScreenPosition() - dragStartScreen;
        auto* top = getTopLevelComponent();
        top->setBounds (dragStartWindow.getX() + delta.getX(),
                        dragStartWindow.getY() + delta.getY(),
                        top->getWidth(), top->getHeight());
    }

    void mouseUp (const juce::MouseEvent& e) override
    {
        if (dragging)
        {
            dragging = false;
            return;
        }

        const int b = hitTest (e.getPosition());
        if (pressed >= 0 && b == pressed)
            perform (pressed);

        pressed = -1;
        repaint();
    }

    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        if (hitTest (e.getPosition()) < 0)
            toggleMaximise();
    }

private:
    void updateHover (const juce::MouseEvent& e)
    {
        const int h = hitTest (e.getPosition());
        if (h != hovered)
        {
            hovered = h;
            repaint();
        }
    }

    int hitTest (juce::Point<int> p) const
    {
        for (int i = 0; i < 4; ++i)
            if (buttons[i].contains (p))
                return i;
        return -1;
    }

    juce::Rectangle<int> buttonRect (int i) const { return buttons[i]; }

    void perform (int b)
    {
        switch (b)
        {
            case 0: if (onHelp) onHelp(); break;
            case 1: minimise(); break;
            case 2: toggleMaximise(); break;
            case 3: juce::JUCEApplication::getInstance()->systemRequestedQuit(); break;
            default: break;
        }
    }

    void minimise()
    {
#if JUCE_WINDOWS
        if (auto* peer = getTopLevelComponent()->getPeer())
        {
            auto* hwnd = reinterpret_cast<HWND> (peer->getNativeHandle());
            if (hwnd != nullptr) ::ShowWindow (hwnd, SW_MINIMIZE);
        }
#else
        if (auto* peer = getTopLevelComponent()->getPeer()) peer->setMinimised (true);
#endif
    }

    void toggleMaximise()
    {
        // 不用 ::ShowWindow(SW_MAXIMIZE)：无边框窗口走系统最大化会铺满整屏盖住任务栏，
        // 底部按钮被挡。改为显式最大化到工作区（与任务栏齐平），恢复时回默认尺寸。
        auto* top = getTopLevelComponent();
        if (maximised)
        {
            maximised = false;
            top->setBounds (restoreBounds);
        }
        else
        {
            restoreBounds = top->getBounds();
#if JUCE_WINDOWS
            // 使用窗口所在显示器的 rcWork（而非总是返回主屏的 SPI_GETWORKAREA），
            // 并将物理像素按该屏 DPI 换算为逻辑像素，避免多屏/异 DPI 缩放下错位或溢出。
            RECT wa {};
            bool gotWa = false;
            if (auto* peer = top->getPeer())
            {
                if (auto* hwnd = reinterpret_cast<HWND> (peer->getNativeHandle()))
                {
                    MONITORINFO mi {};
                    mi.cbSize = sizeof (mi);
                    if (auto hmon = ::MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST))
                        if (::GetMonitorInfoW (hmon, &mi)) { wa = mi.rcWork; gotWa = true; }
                }
            }
            if (! gotWa)
                gotWa = (::SystemParametersInfo (SPI_GETWORKAREA, 0, &wa, 0) != 0);
            if (gotWa)
            {
                auto phys = juce::Rectangle<int> (static_cast<int> (wa.left), static_cast<int> (wa.top),
                                                  static_cast<int> (wa.right - wa.left),
                                                  static_cast<int> (wa.bottom - wa.top));
                const auto& displays = juce::Desktop::getInstance().getDisplays();
                const auto* d = displays.getDisplayForRect (phys, true);
                if (d == nullptr) d = displays.getDisplayForPoint (top->getScreenPosition(), false);
                top->setBounds (displays.physicalToLogical (phys, d));
            }
#else
            top->setBounds (juce::Desktop::getInstance().getDisplays().getMainDisplay().userBounds.roundToInt());
#endif
            maximised = true;
        }
        repaint();
    }

    std::function<void()> onHelp;
    juce::Image appIcon;
    juce::Rectangle<int> buttons[4];
    int hovered = -1;
    int pressed  = -1;
    bool dragging = false;
    bool maximised = false;
    juce::Rectangle<int> restoreBounds;
    juce::Point<int> dragStartScreen;
    juce::Point<int> dragStartWindow;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TitleBarComponent)
};

//==============================================================================
// 全局默认中文字体（思源黑体开源商用字体），确保未单独挂载 L&F 的弹窗/控件也不出现豆腐块
class ChineseLookAndFeel : public juce::LookAndFeel_V4
{
public:
    juce::Font getTextButtonFont (juce::TextButton&, int) override { return vmUiFont (14.0f); }
    juce::Font getLabelFont (juce::Label&) override                { return vmUiFont (13.0f); }
    juce::Font getPopupMenuFont() override                         { return vmUiFont (13.0f); }
    juce::Font getComboBoxFont (juce::ComboBox&) override          { return vmUiFont (13.0f); }
};

//==============================================================================
class VoxMomentsApplication : public juce::JUCEApplication
{
public:
    VoxMomentsApplication() = default;

    const juce::String getApplicationName() override       { return "VoxMoments"; }
    const juce::String getApplicationVersion() override    { return "0.1.0"; }
    bool moreThanOneInstanceAllowed() override             { return false; }

    void initialise (const juce::String&) override
    {
        lookAndFeel = std::make_unique<ChineseLookAndFeel>();
        juce::LookAndFeel::setDefaultLookAndFeel (lookAndFeel.get());
        mainWindow = std::make_unique<MainWindow>();
    }

    void shutdown() override
    {
        mainWindow.reset();
        juce::LookAndFeel::setDefaultLookAndFeel (nullptr);
        lookAndFeel.reset();
        vmShutdownUiFonts();
    }

private:
    //==========================================================================
    class MainWindow : public juce::DocumentWindow
    {
    public:
        MainWindow()
            : juce::DocumentWindow (juce::String::fromUTF8("VoxMoments — 逐词音频效果处理"),
                                    Theme::canvas,
                                    juce::DocumentWindow::allButtons)
        {
            // 深色圆角标题栏：自绘标题栏承担问号与窗口控制，拖动/缩放行为交给 Windows / JUCE。
            setUsingNativeTitleBar (false);
            setTitleBarHeight (0);
            setTitleBarButtonsRequired (0, false);

            auto iconFile = vmFindAppIconFile();   // resources\ 优先，回退同级（见 MainComponent.h）
            auto appIcon = juce::ImageFileFormat::loadFrom (iconFile);
            if (appIcon.isValid()) setIcon (appIcon);   // 任务栏 / Alt-Tab 图标

            setContentOwned (new RootComponent (appIcon), true);
            centreWithSize (1280, 800);
            setResizable (true, true);
            setResizeLimits (1100, 760, 12000, 12000);
            setVisible (true);

#if JUCE_WINDOWS
            if (auto* peer = getPeer())
            {
                // JUCE 9 的 DocumentWindow::setIcon 只重画自绘标题栏，不再往原生窗口
                // 挂 WM_SETICON —— 不显式设置的话任务栏 / Alt-Tab 会退回 EXE 内嵌图标，
                // 换了 app_icon.png 也看不到新图标。这里在窗口可见后显式推给 peer。
                if (appIcon.isValid())
                    peer->setIcon (appIcon);

                auto* hwnd = reinterpret_cast<HWND> (peer->getNativeHandle());
                if (hwnd != nullptr)
                {
                    BOOL dark = TRUE;
                    ::DwmSetWindowAttribute (hwnd, 20, &dark, sizeof (dark));
                    ::DwmSetWindowAttribute (hwnd, 19, &dark, sizeof (dark));

                    // Win11 圆角（33 = DWMWA_WINDOW_CORNER_PREFERENCE, 2 = DWMWCP_ROUND）
                    int round = 2;
                    ::DwmSetWindowAttribute (hwnd, 33, &round, sizeof (round));
                }
            }
#endif
        }

        void closeButtonPressed() override
        {
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
        }

    private:
        class RootComponent : public juce::Component
        {
        public:
            explicit RootComponent (juce::Image appIcon)
            {
                main = std::make_unique<MainComponent>();
                addAndMakeVisible (main.get());

                titleBar = std::make_unique<TitleBarComponent> ([this]
                {
                    this->main->showAbout();
                }, std::move (appIcon));
                addAndMakeVisible (titleBar.get());
            }

            void resized() override
            {
                auto area = getLocalBounds();
                titleBar->setBounds (area.removeFromTop (36));
                main->setBounds (area);
            }

        private:
            std::unique_ptr<MainComponent> main;
            std::unique_ptr<TitleBarComponent> titleBar;

            JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RootComponent)
        };

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainWindow)
    };

    std::unique_ptr<ChineseLookAndFeel> lookAndFeel;
    std::unique_ptr<MainWindow> mainWindow;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VoxMomentsApplication)
};

//==============================================================================
START_JUCE_APPLICATION (VoxMomentsApplication)
