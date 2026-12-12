#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <cmath>

//==============================================================================
// 统一色板：C · 钛金石墨（Graphite Amber Pro），与 Main.cpp 及全部 MainComponent 模块共享
namespace Theme
{
    const juce::Colour canvas       (0xff0e0f12);  // 深石墨主画布
    const juce::Colour toolbarBg    (0xff13151a);  // 顶部标题/工具栏底
    const juce::Colour panel        (0xff16181d);  // 卡片面板底（台词/机架/波形容器）
    const juce::Colour surface      (0xff1f2229);  // 控件默认底
    const juce::Colour elevated     (0xff292d37);  // 控件悬停 / 已加载槽底
    const juce::Colour hairline     (0xff272b35);  // 卡片柔和边框
    const juce::Colour strongBorder (0xff3a404f);  // 控件清晰边界
    const juce::Colour textPrimary  (0xfff0eee9);  // 高对比暖白正文
    const juce::Colour textSecondary(0xffa0a5b2);  // 冷银灰次要文字
    const juce::Colour textMuted    (0xff6f7585);  // 弱化提示文字
    const juce::Colour amber        (0xffe8a848);  // 香槟琥珀金主强调色
    const juce::Colour amberBright  (0xfff5c46b);  // 琥珀高光（按钮顶部光泽）
    const juce::Colour amberDim     (0xffb87e28);  // 沉稳暗金
    const juce::Colour amberText    (0xff14110b);  // 琥珀底上的深色高对比文字
    const juce::Colour teal         (0xff46c2b4);  // 冰青碧辅助色（播放头 / 已应用）
    const juce::Colour hoverGlow    (0xfff0b254);  // 柔和香槟金悬停光晕
    const juce::Colour waveBg       (0xff121419);  // 波形凹槽底
    const juce::Colour waveFill     (0xff7d8597);  // 未选波形冷银灰
    const juce::Colour waveSelFill  (0xfff0ba65);  // 选中段香槟金波形
}

//==============================================================================
// 资源文件定位：优先 EXE 同级 resources\，找不到再回退 EXE 同级原位。
inline juce::File vmFindResourceFile (const juce::String& fileName)
{
    const auto exeDir = juce::File::getSpecialLocation (
        juce::File::currentExecutableFile).getParentDirectory();
    const auto inRes = exeDir.getChildFile ("resources").getChildFile (fileName);
    if (inRes.existsAsFile()) return inRes;
    return exeDir.getChildFile (fileName);
}

inline juce::File vmFindAppIconFile()
{
    return vmFindResourceFile ("app_icon.png");
}

//==============================================================================
// 全局商用安全字体：思源黑体简体中文（Source Han Sans CN Normal，Apache 2.0 开源可商用）。
// 从 resources\SourceHanSansCN-Normal.ttf 加载一次并缓存；退出时经 vmShutdownUiFonts() 释放，
// 避免在 JUCE 内存泄漏检测器之后析构静态 Typeface。
namespace VmFontStore
{
    inline juce::Typeface::Ptr& cachedTypeface()
    {
        static juce::Typeface::Ptr tf;
        return tf;
    }
    inline bool& loadAttempted()
    {
        static bool attempted = false;
        return attempted;
    }
}

inline juce::Typeface::Ptr vmUiTypeface()
{
    auto& tf = VmFontStore::cachedTypeface();
    auto& attempted = VmFontStore::loadAttempted();
    if (! attempted)
    {
        attempted = true;
        const auto fontFile = vmFindResourceFile ("SourceHanSansCN-Normal.ttf");
        if (fontFile.existsAsFile())
        {
            juce::MemoryBlock mb;
            if (fontFile.loadFileAsData (mb) && mb.getSize() > 0)
                tf = juce::Typeface::createSystemTypefaceFor (mb.getData(), mb.getSize());
        }
    }
    return tf;
}

inline void vmShutdownUiFonts()
{
    VmFontStore::cachedTypeface() = nullptr;
    VmFontStore::loadAttempted() = false;
}

inline juce::Font vmUiFont (float size, bool bold = false)
{
    if (auto tf = vmUiTypeface(); tf != nullptr)
    {
        auto f = juce::Font (juce::FontOptions (tf).withHeight (size));
        return bold ? f.boldened() : f;
    }
    return juce::Font (juce::FontOptions ("Source Han Sans CN", size,
                                          bold ? juce::Font::bold : juce::Font::plain));
}

//==============================================================================
// 弹窗统一样式（AlertWindow 暖棕深色 + 确认琥珀主按钮 / 取消深灰按钮）
inline void vmStyleAlertWindow (juce::AlertWindow& aw)
{
    aw.setColour (juce::AlertWindow::backgroundColourId, Theme::panel);
    aw.setColour (juce::AlertWindow::textColourId,       Theme::textPrimary);
    aw.setColour (juce::AlertWindow::outlineColourId,    Theme::strongBorder);

    for (auto* child : aw.getChildren())
    {
        if (auto* b = dynamic_cast<juce::TextButton*> (child))
        {
            const auto t = b->getButtonText();
            const bool cancelish = t.contains (juce::String::fromUTF8 ("取消"))
                                || t.contains (juce::String::fromUTF8 ("关闭"));
            if (! cancelish)
            {
                b->setColour (juce::TextButton::buttonColourId,   Theme::amber);
                b->setColour (juce::TextButton::buttonOnColourId, Theme::amber);
                b->setColour (juce::TextButton::textColourOffId,  Theme::amberText);
                b->setColour (juce::TextButton::textColourOnId,   Theme::amberText);
            }
            else
            {
                b->setColour (juce::TextButton::buttonColourId,   Theme::surface);
                b->setColour (juce::TextButton::buttonOnColourId, Theme::elevated);
                b->setColour (juce::TextButton::textColourOffId,  Theme::textPrimary);
                b->setColour (juce::TextButton::textColourOnId,   Theme::textPrimary);
            }
        }
        else if (auto* te = dynamic_cast<juce::TextEditor*> (child))
        {
            te->setColour (juce::TextEditor::backgroundColourId,     Theme::surface);
            te->setColour (juce::TextEditor::textColourId,           Theme::textPrimary);
            te->setColour (juce::TextEditor::outlineColourId,        Theme::strongBorder);
            te->setColour (juce::TextEditor::focusedOutlineColourId, Theme::amber);
            te->setColour (juce::TextEditor::highlightColourId,      Theme::amber.withAlpha (0.35f));
        }
    }
}

//==============================================================================
// 声像文字格式化与试听/导出共用 Balance 声像增益律（单一真相源）
inline juce::String vmFormatPanLabel (float pan)
{
    const int p = (int) std::round (pan * 100.0f);
    if (p < -1) return "L " + juce::String (-p);
    if (p >  1) return "R " + juce::String (p);
    return juce::String::fromUTF8 ("C 居中");
}

inline void vmApplyBalanceGainPan (juce::AudioBuffer<float>& buf, int start, int numSamples,
                                   float gainDb, float pan)
{
    if (numSamples <= 0 || buf.getNumChannels() <= 0) return;
    const float g = juce::Decibels::decibelsToGain (gainDb, -96.0f);
    const float p = juce::jlimit (-1.0f, 1.0f, pan);
    if (std::abs (g - 1.0f) <= 1.0e-6f && std::abs (p) <= 1.0e-6f) return;
    if (buf.getNumChannels() == 1)
    {
        if (std::abs (g - 1.0f) > 1.0e-6f)
            buf.applyGain (0, start, numSamples, g);
        return;
    }
    // 0 dB center balance 律：居中左右各 ×1，左偏衰减右声道，右偏衰减左声道
    const float gL = g * (p > 0.0f ? (1.0f - p) : 1.0f);
    const float gR = g * (p < 0.0f ? (1.0f + p) : 1.0f);
    if (std::abs (gL - 1.0f) > 1.0e-6f) buf.applyGain (0, start, numSamples, gL);
    if (std::abs (gR - 1.0f) > 1.0e-6f) buf.applyGain (1, start, numSamples, gR);
}
