#if VM_ENABLE_SELFTESTS

#include "MainComponent.h"
#include "McpServer.h"
#include "LoudnessNormalise.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

void MainComponent::runCliSelfTestsIfRequested()
{
    const auto cliArgs = juce::JUCEApplication::getCommandLineParameterArray();
    const bool cliScan = cliArgs.contains ("--scan-plugins");
    juce::ignoreUnused (cliScan);

    // --test-ctrlreset[=<slotIndex>]：验证「Ctrl+点击控件本身」的两条独立路径。
    // 造偏离状态 → 分别触发推子 Ctrl 归零 / 槽位 Ctrl 清空 → 导出 JSON。
    if (cliArgs.contains ("--test-ctrlreset"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_ctrlreset_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out]
        {
            if (safeThis == nullptr || safeThis->selFirst < 0) return;

            for (const auto& t : safeThis->knownPluginList.getTypes())
            {
                if (! t.name.containsIgnoreCase ("API-2500")) continue;
                juce::String err;
                if (auto inst = safeThis->pluginFormatManager.createPluginInstance (t, 48000.0, 512, err))
                {
                    auto& s = safeThis->current.slots[0];
                    s.instance = std::move (inst);
                    s.name = t.name;
                    s.identifier = t.createIdentifierString();
                    s.instance->setPlayConfigDetails (2, 2, 48000.0, 512);
                    s.instance->prepareToPlay (48000.0, 512);
                    safeThis->updateSlotButtonText (0);
                }
                break;
            }
            safeThis->levelSlider.setValue (5.2, juce::sendNotificationSync);
            safeThis->panSlider.setValue   (0.35, juce::sendNotificationSync);

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            r->setProperty ("beforeGain", safeThis->current.gainDb);
            r->setProperty ("beforePan",  safeThis->current.pan);
            r->setProperty ("beforeSlot", safeThis->current.slots[0].identifier.isNotEmpty() ? 1 : 0);

            // Ctrl+点电平推子：只有电平回中，声像与插件都不动
            safeThis->levelSlider.resetByCtrl();
            r->setProperty ("afterLevelCtrlGain", safeThis->current.gainDb);
            r->setProperty ("afterLevelCtrlPan",  safeThis->current.pan);
            r->setProperty ("afterLevelCtrlSlot", safeThis->current.slots[0].identifier.isNotEmpty() ? 1 : 0);

            // Ctrl+点声像推子：只有声像回中
            safeThis->panSlider.resetByCtrl();
            r->setProperty ("afterPanCtrlGain", safeThis->current.gainDb);
            r->setProperty ("afterPanCtrlPan",  safeThis->current.pan);

            // Ctrl+点槽 1：只有该槽清空，推子不受影响
            safeThis->slotButtons[0].clearByCtrl();
            r->setProperty ("afterSlotCtrlSlot", safeThis->current.slots[0].instance != nullptr ? 1 : 0);
            r->setProperty ("afterSlotCtrlGain", safeThis->current.gainDb);

            const bool ok = std::abs (safeThis->current.gainDb) < 1.0e-6f
                         && std::abs (safeThis->current.pan) < 1.0e-6f
                         && safeThis->current.slots[0].instance == nullptr;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-bypass：插槽左侧的小开关（临时禁用）。挂上插件 → 禁用 → 这时点「应用」，
    // 记下来的这条记录里不该有它（试听没听到，就不该存进去）；恢复后再应用一次又回来了。
    // 顺带看清空槽之后小开关是否跟着置灰。
    if (cliArgs.contains ("--test-bypass"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_bypass_test.json");
        const bool peek = cliArgs.contains ("--test-bypass-peek");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        // 冷启动（插件列表还没扫完）时词表可能还没落位，selFirst 会是 -1：
        // 等它到位再跑，而不是直接放弃 —— 放弃就等于这条自检永远写不出结果。
        auto step = std::make_shared<std::function<void (int)>>();
        *step = [safeThis, out, peek, step] (int attempt)
        {
            if (safeThis == nullptr) return;
            if (safeThis->selFirst < 0)
            {
                if (attempt < 20)
                    juce::Timer::callAfterDelay (500, [step, attempt] { (*step) (attempt + 1); });
                return;
            }

            for (const auto& t : safeThis->knownPluginList.getTypes())
            {
                if (! t.name.containsIgnoreCase ("API-2500")) continue;
                juce::String err;
                if (auto inst = safeThis->pluginFormatManager.createPluginInstance (t, 48000.0, 512, err))
                {
                    auto& s = safeThis->current.slots[0];
                    s.instance = std::move (inst);
                    s.name = t.name;
                    s.identifier = t.createIdentifierString();
                    s.instance->setPlayConfigDetails (2, 2, 48000.0, 512);
                    s.instance->prepareToPlay (48000.0, 512);
                    safeThis->updateSlotButtonText (0);
                }
                break;
            }

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            auto& s = safeThis->current.slots[0];
            const juce::String id = s.identifier;
            r->setProperty ("loaded", s.instance != nullptr ? 1 : 0);
            r->setProperty ("btnEnabledOnLoad", safeThis->bypassButtons[0].isEnabled() ? 1 : 0);

            safeThis->toggleSlotBypass (0);
            r->setProperty ("bypassed", s.bypassed ? 1 : 0);
            r->setProperty ("btnGlyph", safeThis->bypassButtons[0].isBypassed() ? 1 : 0);
            r->setProperty ("stillLoaded", (s.instance != nullptr && s.identifier == id) ? 1 : 0);

            safeThis->applyMoment();
            const auto numMoments = safeThis->moments.size();
            const auto& recByp = safeThis->moments.back().slots[0];
            r->setProperty ("bakedKeeps", (recByp.identifier == id && recByp.bypassed) ? 1 : 0);
            r->setProperty ("bakedRenders", MainComponent::slotRenders (recByp) ? 1 : 0);

            safeThis->toggleSlotBypass (0);
            r->setProperty ("restored", s.bypassed ? 0 : 1);

            // --test-bypass-peek：停在禁用态、不写结果也不退出，配合 ui_probe 截图看斜线样式
            if (peek)
            {
                safeThis->toggleSlotBypass (0);
                return;
            }
            safeThis->applyMoment();   // 同一段再应用一次是更新记录，不该新增
            const auto& recOn = safeThis->moments.back().slots[0];
            r->setProperty ("bakedIncluded", recOn.identifier == id ? 1 : 0);
            r->setProperty ("bakedActiveAfter", (recOn.identifier == id
                                                 && MainComponent::slotRenders (recOn)) ? 1 : 0);
            r->setProperty ("noDupMoment", safeThis->moments.size() == numMoments ? 1 : 0);

            safeThis->clearSlot (0);
            r->setProperty ("btnDisabledOnEmpty", safeThis->bypassButtons[0].isEnabled() ? 0 : 1);

            const bool ok = r->getProperty ("loaded").operator int() == 1
                         && r->getProperty ("btnEnabledOnLoad").operator int() == 1
                         && r->getProperty ("bypassed").operator int() == 1
                         && r->getProperty ("btnGlyph").operator int() == 1
                         && r->getProperty ("stillLoaded").operator int() == 1
                         && r->getProperty ("bakedKeeps").operator int() == 1
                         && r->getProperty ("bakedRenders").operator int() == 0
                         && r->getProperty ("restored").operator int() == 1
                         && r->getProperty ("bakedIncluded").operator int() == 1
                         && r->getProperty ("noDupMoment").operator int() == 1
                         && r->getProperty ("bakedActiveAfter").operator int() == 1
                         && r->getProperty ("btnDisabledOnEmpty").operator int() == 1;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        };
        juce::Timer::callAfterDelay (1900, [step] { (*step) (0); });
    }

    // --test-slotclick：验证「已加载槽位左键直接打开插件界面、不弹菜单」（不依赖 OS 级鼠标注入）
    if (cliArgs.contains ("--test-slotclick"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_slotclick_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out]
        {
            if (safeThis == nullptr) return;

            // 槽 1 装 API-2500（与 --test-reset 相同的安全路径，不开窗）
            for (const auto& t : safeThis->knownPluginList.getTypes())
            {
                if (! t.name.containsIgnoreCase ("API-2500")) continue;
                juce::String err;
                if (auto inst = safeThis->pluginFormatManager.createPluginInstance (t, 48000.0, 512, err))
                {
                    auto& s = safeThis->current.slots[0];
                    s.instance   = std::move (inst);
                    s.name       = t.name;
                    s.identifier = t.createIdentifierString();
                    s.instance->setPlayConfigDetails (2, 2, 48000.0, 512);
                    s.instance->prepareToPlay (48000.0, 512);
                    safeThis->updateSlotButtonText (0);
                }
                break;
            }

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            r->setProperty ("hadInstance",  safeThis->current.slots[0].instance != nullptr ? 1 : 0);
            r->setProperty ("windowBefore", safeThis->current.slots[0].window   != nullptr ? 1 : 0);
            if (safeThis->current.slots[0].instance != nullptr)
                safeThis->slotButtons[0].onClick();     // 模拟左键点击已加载的槽位
            r->setProperty ("windowAfter",  safeThis->current.slots[0].window   != nullptr ? 1 : 0);

            // 菜单异步弹出：先确认左键没有弹菜单；再触发右键，确认菜单仍能弹出（更换/清空入口）
            juce::Timer::callAfterDelay (250, [safeThis, out, r]
            {
                int modalLeft = -1;
                if (auto* mm = juce::ModalComponentManager::getInstance())
                    modalLeft = mm->getNumModalComponents();
                r->setProperty ("modalAfterLeft", modalLeft);

                if (safeThis != nullptr) safeThis->slotButtons[0].onRightClick();

                // showMenuAsync 是同步进模态的，只有立刻读才数得到菜单窗口。
                // 延后 300ms 再读：自动化环境下本应用不是前台，JUCE 会把弹层自己收掉，
                // 计数归零——那是探针取错采样时机，不是右键菜单没弹。
                int modalRightNow = -1;
                if (auto* mm = juce::ModalComponentManager::getInstance())
                    modalRightNow = mm->getNumModalComponents();
                r->setProperty ("modalRightImmediate", modalRightNow);

                juce::Timer::callAfterDelay (300, [safeThis, out, r, modalRightNow]
                {
                    int modalRight = -1;
                    if (auto* mm = juce::ModalComponentManager::getInstance())
                        modalRight = mm->getNumModalComponents();
                    r->setProperty ("modalAfterRight", modalRight);

                    // 菜单可能还开着，先收掉再退出，避免残留模态挡住退出流程
                    if (auto* mm = juce::ModalComponentManager::getInstance())
                        mm->cancelAllModalComponents();

                    const bool ok = r->getProperty ("hadInstance").operator int() == 1
                                 && r->getProperty ("windowBefore").operator int() == 0
                                 && r->getProperty ("windowAfter").operator int() == 1
                                 && r->getProperty ("modalAfterLeft").operator int() == 0
                                 && (modalRightNow > 0 || modalRight > 0);
                    r->setProperty ("gate", ok ? "pass" : "fail");
                    out.replaceWithText (juce::JSON::toString (juce::var (r), true));
                    juce::Timer::callAfterDelay (300, []
                    { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
                });
            });
        });
    }

    // --test-bypassround：用户现场复现。某段里把插件临时关掉 -> 切到别的选区 -> 再点回来，
    // 这个插件必须还在（连参数一起），而且仍然是关着的状态。Bypass 是旁通，不是删除。
    // 写 %TEMP%\vm_bypassround_test.json。配 --test-load / --test-words / --test-select。
    if (cliArgs.contains ("--test-bypassround"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_bypassround_test.json");
        const bool peek = cliArgs.contains ("--test-bypassround-peek");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out, peek]
        {
            if (safeThis == nullptr || safeThis->selFirst < 0
                || safeThis->words.size() < 12) return;

            const int fa = safeThis->selFirst;
            const int la = safeThis->selLast;
            const int fb = (int) safeThis->words.size() - 4;
            const int lb = (int) safeThis->words.size() - 1;

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            r->setProperty ("selA", juce::String (fa) + "-" + juce::String (la));

            // 槽 1 装 API-2500
            for (const auto& t : safeThis->knownPluginList.getTypes())
            {
                if (! t.name.containsIgnoreCase ("API-2500")) continue;
                juce::String err;
                if (auto inst = safeThis->pluginFormatManager.createPluginInstance (t, 48000.0, 512, err))
                {
                    auto& s = safeThis->current.slots[0];
                    s.instance = std::move (inst);
                    s.name = t.name;
                    s.identifier = t.createIdentifierString();
                    s.instance->setPlayConfigDetails (2, 2, 48000.0, 512);
                    s.instance->prepareToPlay (48000.0, 512);
                    safeThis->updateSlotButtonText (0);
                }
                break;
            }
            const juce::String id = safeThis->current.slots[0].identifier;
            r->setProperty ("plugin", safeThis->current.slots[0].name);

            safeThis->applyMoment();          // A 段：插件在线、启用
            safeThis->toggleSlotBypass (0);   // 用户点左边小开关，临时关掉

            // 切到另一段并把它也「应用」成空机架（模拟用户先去别处做了一段没挂插件的效果）
            safeThis->selFirst = fb;
            safeThis->selLast  = lb;
            safeThis->preciseSelection = false;
            safeThis->selectionToMoment (false);
            safeThis->clearSlot (0);
            safeThis->applyMoment();
            const bool recBEmpty = safeThis->moments.back().slots[0].identifier.isEmpty();
            r->setProperty ("recBEmpty", recBEmpty ? 1 : 0);

            // 点回 A 段：插件连同参数一起回来，并且还是禁用态
            safeThis->setCursorWord (fa + 1);
            auto& s0 = safeThis->current.slots[0];
            const bool pluginBack   = s0.instance != nullptr && s0.identifier == id;
            const bool stillBypassed = s0.bypassed && safeThis->bypassButtons[0].isBypassed();
            const bool btnLive      = safeThis->bypassButtons[0].isEnabled();
            const bool selBack      = safeThis->selFirst == fa && safeThis->selLast == la;

            int recIdx = -1;
            for (int k = 0; k < (int) safeThis->moments.size(); ++k)
                if (safeThis->moments[k].firstWord == fa && safeThis->moments[k].lastWord == la)
                    { recIdx = k; break; }
            const bool recFlagged = recIdx >= 0
                                 && safeThis->moments[recIdx].slots[0].identifier == id
                                 && safeThis->moments[recIdx].slots[0].bypassed
                                 && ! MainComponent::slotRenders (safeThis->moments[recIdx].slots[0]);

            r->setProperty ("pluginBack", pluginBack ? 1 : 0);
            r->setProperty ("stillBypassed", stillBypassed ? 1 : 0);
            r->setProperty ("btnLive", btnLive ? 1 : 0);
            r->setProperty ("selBack", selBack ? 1 : 0);
            r->setProperty ("recFlagged", recFlagged ? 1 : 0);

            if (peek)
            {
                r->setProperty ("gate", "peek");
                out.replaceWithText (juce::JSON::toString (juce::var (r), true));
                return;   // 停在「插件已禁用状态读回机架」这一刻，供截图
            }

            const bool ok = id.isNotEmpty() && pluginBack && stillBypassed && btnLive
                         && selBack && recBEmpty && recFlagged;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-noselection：验证「空槽点击且无选区」弹醒目提示、不打开插件选择器、不改变选区。
    // 必须配 --test-load + --test-words（但不给 --test-select），否则没有词表可测。
    if (cliArgs.contains ("--test-noselection"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_noselection_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        // 启动时若本地没有插件缓存会自动后台扫描，扫描遮罩本身也是模态组件，
        // 会把本用例数模态窗口的判据抢走 —— 所以先等扫描真正落定再点槽位。
        juce::DynamicObject::Ptr r = new juce::DynamicObject ();

        auto runClick = std::make_shared <std::function<void()>> ();
        auto waitScan = std::make_shared <std::function<void(int)>> ();

        *waitScan = [safeThis, runClick, waitScan] (int triesLeft)
        {
            if (safeThis == nullptr) return;

            if (safeThis->isScanningPlugins() && triesLeft > 0)
            {
                juce::Timer::callAfterDelay (500, [waitScan, triesLeft]
                { if (waitScan != nullptr) (*waitScan) (triesLeft - 1); });
                return;
            }
            if (*runClick != nullptr) (*runClick) ();
        };

        *runClick = [safeThis, out, r]
        {
            if (safeThis == nullptr) return;

            r->setProperty ("words", (int) safeThis->words.size());
            r->setProperty ("selBefore", safeThis->selFirst);

            safeThis->slotButtons[1].onClick();   // 空槽 2 左键

            r->setProperty ("selAfter", safeThis->selFirst);
            r->setProperty ("chooserAfter", safeThis->pluginChooser != nullptr ? 1 : 0);
            r->setProperty ("status", safeThis->statusLabel.getText());

            juce::Timer::callAfterDelay (250, [safeThis, out, r]
            {
                if (safeThis == nullptr) return;

                int modal = -1;
                if (auto* mm = juce::ModalComponentManager::getInstance())
                    modal = mm->getNumModalComponents();
                r->setProperty ("modal", modal);

                const bool ok = r->getProperty ("words").operator int() > 0
                             && r->getProperty ("selBefore").operator int() == -1
                             && r->getProperty ("selAfter").operator int() == -1
                             && r->getProperty ("chooserAfter").operator int() == 0
                             && modal > 0
                             && r->getProperty ("status").toString().contains ("请先点选");
                r->setProperty ("gate", ok ? "pass" : "fail");
                out.replaceWithText (juce::JSON::toString (juce::var (r), true));

                if (auto* mm = juce::ModalComponentManager::getInstance())
                    mm->cancelAllModalComponents();
                juce::Timer::callAfterDelay (300, []
                {
                    if (auto* app = juce::JUCEApplication::getInstance())
                        app->systemRequestedQuit();
                });
            });
        };

        juce::Timer::callAfterDelay (1900, [waitScan] { if (waitScan != nullptr) (*waitScan) (60); });
    }

    // --test-restore：验证「应用效果→清空槽→点回原选区」能否夺回已应用的插件链。
    // 逐步导出每步机架与记录状态，定位不回载的断点。配 --test-load/--test-words/--test-select。
    if (cliArgs.contains ("--test-restore"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_restore_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out]
        {
            if (safeThis == nullptr || safeThis->selFirst < 0) return;
            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            const int first = safeThis->selFirst;
            const int last  = safeThis->selLast;
            r->setProperty ("first", first);
            r->setProperty ("last", last);

            // 装插件到槽1
            for (const auto& t : safeThis->knownPluginList.getTypes())
            {
                if (! t.name.containsIgnoreCase ("API-2500")) continue;
                juce::String err;
                if (auto inst = safeThis->pluginFormatManager.createPluginInstance (t, 48000.0, 512, err))
                {
                    auto& s = safeThis->current.slots[0];
                    s.instance = std::move (inst);
                    s.name = t.name;
                    s.identifier = t.createIdentifierString();
                    s.instance->setPlayConfigDetails (2, 2, 48000.0, 512);
                    s.instance->prepareToPlay (48000.0, 512);
                    safeThis->updateSlotButtonText (0);
                }
                break;
            }
            safeThis->levelSlider.setValue (4.8,  juce::sendNotificationSync);
            safeThis->panSlider.setValue   (-0.42, juce::sendNotificationSync);
            safeThis->applyMoment();
            r->setProperty ("appliedSlot", safeThis->current.slots[0].identifier.isNotEmpty() ? 1 : 0);
            r->setProperty ("appliedMoments", (int) safeThis->moments.size());
            r->setProperty ("appliedGain", safeThis->current.gainDb);
            r->setProperty ("chainFirst", safeThis->chainMomentFirst);

            // 清空槽1（模拟 Ctrl+点槽）
            safeThis->clearSlot (0);
            r->setProperty ("clearedSlot", safeThis->current.slots[0].identifier.isNotEmpty() ? 1 : 0);
            r->setProperty ("clearedChainFirst", safeThis->chainMomentFirst);
            r->setProperty ("clearedMoments", (int) safeThis->moments.size());

            // 点回原选区：走 selectSingleWord → selectionToMoment(true) → restoreChainForSelection
            safeThis->selectSingleWord (first);
            r->setProperty ("selFirstAfterClick", safeThis->selFirst);
            r->setProperty ("selLastAfterClick", safeThis->selLast);
            r->setProperty ("restoredSlot", safeThis->current.slots[0].identifier.isNotEmpty() ? 1 : 0);
            r->setProperty ("restoredInstance", safeThis->current.slots[0].instance != nullptr ? 1 : 0);
            r->setProperty ("restoredGain", safeThis->current.gainDb);
            r->setProperty ("restoredPan", safeThis->current.pan);
            r->setProperty ("restoreChainFirst", safeThis->chainMomentFirst);

            const bool ok = r->getProperty ("appliedSlot").operator int() == 1
                         && r->getProperty ("clearedSlot").operator int() == 0
                         && r->getProperty ("clearedMoments").operator int() >= 1
                         && r->getProperty ("restoredSlot").operator int() == 1
                         && r->getProperty ("restoredInstance").operator int() == 1
                         && std::abs (safeThis->current.gainDb - 4.8f) < 1.0e-3f
                         && std::abs (safeThis->current.pan + 0.42f) < 1.0e-3f;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-caretselect：光标回到「已做过效果」那段时，选区要跟着读回来。
    // 覆盖三条：单击该段内的词、波形上把播放指针点进该段、点在没有记录的词上（不该伪造选区）。
    // 写 %TEMP%\vm_caretselect_test.json。配 --test-load / --test-words / --test-select。
    if (cliArgs.contains ("--test-caretselect"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_caretselect_test.json");
        const bool peek = cliArgs.contains ("--test-caretselect-peek");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out, peek]
        {
            if (safeThis == nullptr) return;
            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            const int first = safeThis->selFirst;
            const int last  = safeThis->selLast;
            r->setProperty ("first", first);
            r->setProperty ("last", last);
            if (first < 0 || last <= first)
            {
                r->setProperty ("gate", "no-selection");
                out.replaceWithText (juce::JSON::toString (juce::var (r), true));
                juce::Timer::callAfterDelay (300, []
                { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
                return;
            }

            // 应用这一段，并把时间拖到词边界之外：恢复时必须按拖后的值原样回来
            safeThis->current.gainDb = 2.5f;
            safeThis->current.pan    = -0.3f;
            safeThis->syncGainPanControls();
            safeThis->applyMoment();
            safeThis->selStart -= 0.05;
            safeThis->selEnd   += 0.07;
            safeThis->preciseSelection = true;
            safeThis->applyMoment();   // 同一段再应用 = 覆盖这条记录
            const double recStart = safeThis->moments.back().start;
            const double recEnd   = safeThis->moments.back().end;
            r->setProperty ("moments", (int) safeThis->moments.size());
            r->setProperty ("recStart", recStart);
            r->setProperty ("recEnd", recEnd);

            // 1) 清掉选区后单击该段中间的词 -> 词区间与精确时间都要读回
            safeThis->selFirst = safeThis->selLast = -1;
            safeThis->preciseSelection = false;
            safeThis->setCursorWord ((first + last) / 2);
            const bool wordsBack = safeThis->selFirst == first && safeThis->selLast == last;
            const bool timeBack  = std::abs (safeThis->selStart - recStart) < 1.0e-6
                                && std::abs (safeThis->selEnd   - recEnd)   < 1.0e-6;
            const bool gainBack  = std::abs (safeThis->current.gainDb - 2.5f) < 1.0e-3f
                                && std::abs (safeThis->current.pan + 0.3f) < 1.0e-3f;
            r->setProperty ("wordsBack", wordsBack ? 1 : 0);
            r->setProperty ("timeBack", timeBack ? 1 : 0);
            r->setProperty ("gainBack", gainBack ? 1 : 0);

            // --test-caretselect-peek：停在「选区已读回」这一刻不退出，配合 ui_probe 截图
            if (peek)
            {
                r->setProperty ("gate", "peek");
                out.replaceWithText (juce::JSON::toString (juce::var (r), true));
                return;
            }

            // 2) 波形上把播放指针点进同一段 -> 一样读回
            safeThis->selFirst = safeThis->selLast = -1;
            // 取段中间：recStart 被拖到了词边界之前，+0.02 会落进词间空隙，
            // 按 wordIndexAtTime 的规则那种空隙归给前一个词，测不出这一段。
            safeThis->setPlayheadAtTime ((recStart + recEnd) * 0.5);
            const bool waveBack = safeThis->selFirst == first && safeThis->selLast == last;
            r->setProperty ("waveBack", waveBack ? 1 : 0);

            // 3) 点在没有已应用记录的词上 -> 不该凭空造出选区
            int outside = -1;
            for (int i = (int) safeThis->words.size() - 1; i >= 0; --i)
                if (safeThis->findAppliedMomentFor (i, i) < 0) { outside = i; break; }
            r->setProperty ("outside", outside);
            safeThis->selFirst = safeThis->selLast = -1;
            if (outside >= 0) safeThis->setCursorWord (outside);
            const bool noFakeSel = safeThis->selFirst == -1 && safeThis->selLast == -1;
            r->setProperty ("noFakeSel", noFakeSel ? 1 : 0);

            const bool ok = wordsBack && timeBack && gainBack && waveBack
                         && outside >= 0 && noFakeSel;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-waveform：验证导入音频后缩略图后台回调触发重绘（无需点识别即显示波形）。
    // 必须配 --test-load=<wav>。在 importAudioFile 之后延时取样。
    if (cliArgs.contains ("--test-waveform"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_waveform_test.json");

        juce::Component::SafePointer<MainComponent> safeThis (this);
        // --test-load 在 500ms 导入；这里 2600ms 取样，留足后台扫描时间。
        juce::Timer::callAfterDelay (2600, [safeThis, out]
        {
            if (safeThis == nullptr) return;
            const double total = safeThis->thumbnail.getTotalLength();
            const bool loaded = safeThis->thumbnail.isFullyLoaded();
            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            r->setProperty ("total", total);
            r->setProperty ("fullyLoaded", loaded ? 1 : 0);
            r->setProperty ("updates", safeThis->waveThumbnailUpdates);
            r->setProperty ("viewEnd", safeThis->viewEnd);
            r->setProperty ("gate", (total > 0.0 && loaded
                                     && safeThis->waveThumbnailUpdates > 0
                                     && std::abs (safeThis->viewEnd - total) < 0.01)
                                    ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-handlerange：验证波形拉杆改过的时间范围不会被「应用」按词边界回写覆盖。
    // 必须配 --test-load + --test-words + --test-select=6,30（长选区才有空间缩拉杆）。
    if (cliArgs.contains ("--test-handlerange"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_handlerange_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out]
        {
            if (safeThis == nullptr || safeThis->selFirst < 0 || safeThis->words.empty()) return;

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            const double origStart = safeThis->selStart;
            const double origEnd   = safeThis->selEnd;
            r->setProperty ("origStart", origStart);
            r->setProperty ("origEnd",   origEnd);

            // 模拟用户拖左右拉杆：两端各往里收一点，时间不再是词边界
            safeThis->selStart = origStart + 0.137;
            safeThis->selEnd   = origEnd   - 0.219;
            safeThis->updateWordRangeFromTime();
            const double dragStart = safeThis->selStart;
            const double dragEnd   = safeThis->selEnd;
            r->setProperty ("dragStart", dragStart);
            r->setProperty ("dragEnd",   dragEnd);

            // 应用：BakedMoment 必须记录拉杆时间，且当前 selStart/selEnd 不被回写
            safeThis->applyMoment();
            r->setProperty ("afterApplyStart", safeThis->selStart);
            r->setProperty ("afterApplyEnd",   safeThis->selEnd);
            r->setProperty ("moments", (int) safeThis->moments.size());
            double bakedStart = -1.0, bakedEnd = -1.0;
            for (const auto& m : safeThis->moments)
                if (m.firstWord == safeThis->selFirst && m.lastWord == safeThis->selLast)
                {
                    bakedStart = m.start;
                    bakedEnd   = m.end;
                }
            r->setProperty ("bakedStart", bakedStart);
            r->setProperty ("bakedEnd",   bakedEnd);

            // 重新点词：时间应回到词边界（精确标记复位）
            const int wi = juce::jmin (safeThis->selFirst + 1, (int) safeThis->words.size() - 1);
            if (wi >= 0) safeThis->selectSingleWord (wi);
            r->setProperty ("preciseAfterWord", safeThis->preciseSelection ? 1 : 0);
            r->setProperty ("afterWordStart", safeThis->selStart);
            r->setProperty ("wordStart", wi >= 0 ? safeThis->words[(size_t) wi].start : -1.0);

            const bool ok = origEnd - origStart > 0.5
                         && std::abs (dragStart - (origStart + 0.137)) < 1.0e-9
                         && std::abs (dragEnd   - (origEnd   - 0.219)) < 1.0e-9
                         && std::abs (r->getProperty ("afterApplyStart").toString().getDoubleValue()
                                      - dragStart) < 1.0e-9
                         && std::abs (r->getProperty ("afterApplyEnd").toString().getDoubleValue()
                                      - dragEnd) < 1.0e-9
                         && r->getProperty ("moments").operator int() >= 1
                         && std::abs (bakedStart - dragStart) < 1.0e-9
                         && std::abs (bakedEnd   - dragEnd)   < 1.0e-9
                         && r->getProperty ("preciseAfterWord").operator int() == 0
                         && std::abs (r->getProperty ("afterWordStart").toString().getDoubleValue()
                                      - r->getProperty ("wordStart").toString().getDoubleValue()) < 1.0e-9;
            r->setProperty ("gate", ok ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-bodysel：两处新选区交互，全走合成事件喂真实 handler（本仓库既定做法）：
    //  A. 波形主体：按下=放指针；拖开 ≥5px 升级成拉选区——端点时间=拖的两端（精确语义），
    //     词区间按时间反推；松手不回写。
    //  B. 台词区：同词内拖动（始终没离开按下那个词）也能成 1 词选区（修「最少拖到
    //     第二个词才出选区」），继续往词 14 拖仍正常按锚点扩展。
    // 必须配 --test-load + --test-words（≥24 词），且不要给 --test-select。
    if (cliArgs.contains ("--test-bodysel"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_bodysel_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2800, [safeThis, out]   // 等缩略图后台扫完、视野全览就位
        {
            if (safeThis == nullptr || safeThis->words.size() < 24
                || safeThis->waveArea.isEmpty()
                || safeThis->thumbnail.getTotalLength() <= 0.0)
                return;
            MainComponent* self = safeThis;

            juce::DynamicObject::Ptr r = new juce::DynamicObject ();
            auto& src = *juce::Desktop::getInstance().getMouseSource (0);
            auto mkEv = [&src] (juce::Point<int> pos, juce::Point<int> downPos, juce::Component& comp)
            {
                const auto now = juce::Time::getCurrentTime();
                return juce::MouseEvent (src,
                    juce::Point<float> ((float) pos.x, (float) pos.y),
                    juce::ModifierKeys::noModifiers, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                    &comp, &comp, now,
                    juce::Point<float> ((float) downPos.x, (float) downPos.y), now, 1, false);
            };

            // ---- A. 波形主体拖选：词 5 中点 → 词 9 中点 ----
            const int a = 5, b = 9;
            const auto& wa = self->words[(size_t) a];
            const auto& wb = self->words[(size_t) b];
            const double t0 = (wa.start + wa.end) * 0.5;
            const double t1 = (wb.start + wb.end) * 0.5;
            const int yc = self->waveBody().getCentreY();
            const juce::Point<int> p0 (juce::roundToInt (self->waveTimeToX (t0)), yc);
            const juce::Point<int> p1 (juce::roundToInt (self->waveTimeToX (t1)), yc);
            // 断言全部对着「像素换算回来的时间」，别对 t0/t1——坐标取整有 ~10ms 误差
            const double e0 = self->xToWaveTime (p0.x);
            const double e1 = self->xToWaveTime (p1.x);
            r->setProperty ("pxDrag", p1.x - p0.x);

            self->mouseDown (mkEv (p0, p0, *self));
            const bool pressOk = self->dragMode == MainComponent::DragMode::playhead
                              && std::abs (self->playheadSec - e0) < 1.0e-5;

            self->mouseDrag (mkEv (p1, p0, *self));
            const bool rangeOk = self->dragMode == MainComponent::DragMode::bodyRange;
            r->setProperty ("pressOk", pressOk ? 1 : 0);
            r->setProperty ("rangeOk", rangeOk ? 1 : 0);
            r->setProperty ("selStart", self->selStart);
            r->setProperty ("selEnd",   self->selEnd);
            r->setProperty ("selFirst", self->selFirst);
            r->setProperty ("selLast",  self->selLast);
            r->setProperty ("precise",  self->preciseSelection ? 1 : 0);
            const bool timeOk  = std::abs (self->selStart - e0) < 1.0e-5
                              && std::abs (self->selEnd   - e1) < 1.0e-5;
            const bool wordOk  = self->selFirst == a && self->selLast == b;
            const bool precOk  = self->preciseSelection;
            self->mouseUp (mkEv (p1, p1, *self));
            const bool holdOk  = self->selFirst == a && std::abs (self->selEnd - e1) < 1.0e-5;

            // ---- B. 台词区同词内拖动：词 10 原地拖 6px（纵向偏移保证命中的还是它）----
            const juce::Point<int> c10 = self->transcript.wordCentreForTest (10);
            const juce::Point<int> c14 = self->transcript.wordCentreForTest (14);
            bool oneOk = false, oneTimeOk = false, extendOk = false;
            if (c10.x >= 0 && c14.x >= 0)
            {
                self->transcript.mouseDown (mkEv (c10, c10, self->transcript));
                const juce::Point<int> d10 (c10.x, c10.y + 6);
                self->transcript.mouseDrag (mkEv (d10, c10, self->transcript));
                oneOk = self->selFirst == 10 && self->selLast == 10;
                const auto& w10 = self->words[10];
                oneTimeOk = std::abs (self->selStart - w10.start) < 0.01
                         && std::abs (self->selEnd   - w10.end)   < 0.01
                         && ! self->preciseSelection;   // 词选区时间回到词边界
                self->transcript.mouseDrag (mkEv (c14, c10, self->transcript));
                extendOk = self->selFirst == 10 && self->selLast == 14;
                self->transcript.mouseUp (mkEv (c14, c10, self->transcript));
            }
            r->setProperty ("paneFound", (c10.x >= 0 && c14.x >= 0) ? 1 : 0);
            r->setProperty ("oneWordSel", oneOk ? 1 : 0);
            r->setProperty ("oneWordTime", oneTimeOk ? 1 : 0);
            r->setProperty ("extendSel", extendOk ? 1 : 0);

            const bool gate = pressOk && rangeOk && timeOk && wordOk && precOk && holdOk
                           && c10.x >= 0 && c14.x >= 0 && oneOk && oneTimeOk && extendOk;
            r->setProperty ("gate", gate ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (r), true));
            juce::Timer::callAfterDelay (300, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-asr=<wav> [--test-asr-cpu] [--test-asr-out=<json>]：
    // 端到端验证宿主 → CrispASR 脚本链路。导入音频 → 走完整 runASRWith → 导出词表快照。
    {
        juce::String asrWav, asrOut;
        bool asrCpu = cliArgs.contains ("--test-asr-cpu");
        for (const auto& a : cliArgs)
        {
            if (a.startsWith ("--test-asr="))     asrWav = a.fromFirstOccurrenceOf ("=", false, false);
            if (a.startsWith ("--test-asr-out=")) asrOut = a.fromFirstOccurrenceOf ("=", false, false);
            // 配 --test-asr：把每次进度推进 (时间, 百分比) 记下来，证明进度条真的在走
            if (a.startsWith ("--test-asr-progress="))
                asrTracePath = a.fromFirstOccurrenceOf ("=", false, false);
        }
        if (asrWav.isNotEmpty())
        {
            juce::File out (asrOut.isNotEmpty() ? asrOut
                            : (juce::File::getSpecialLocation (juce::File::tempDirectory)
                               .getChildFile ("vm_asr_selftest.json").getFullPathName()));
            juce::Component::SafePointer<MainComponent> safeThis (this);
            juce::Timer::callAfterDelay (500, [safeThis, asrWav, asrCpu, out]
            {
                if (safeThis == nullptr) return;
                safeThis->importAudioFile (juce::File (asrWav));
                safeThis->runASRWith (asrCpu, {});
                // 轮询等 busy 落回：脚本线程结束会在消息线程解锁并回填词表
                auto poll = std::make_shared<std::function<void (int)>>();
                *poll = [poll, safeThis, out] (int count)
                {
                    if (safeThis == nullptr) return;
                    if (safeThis->busy.load() && count < 180)
                    {
                        juce::Timer::callAfterDelay (500, [poll, count] { (*poll)(count + 1); });
                        return;
                    }
                    juce::DynamicObject::Ptr root = new juce::DynamicObject();
                    root->setProperty ("words", (int) safeThis->words.size());
                    root->setProperty ("first", safeThis->words.empty() ? juce::String()
                                       : safeThis->words.front().text);
                    root->setProperty ("last", safeThis->words.empty() ? juce::String()
                                       : safeThis->words.back().text);
                    root->setProperty ("text", safeThis->transcriptText.substring (0, 60));
                    root->setProperty ("gate", safeThis->words.size() > 10 ? "pass" : "fail");
                    if (safeThis->asrTracePath.isNotEmpty())
                    {
                        root->setProperty ("progressTrace", safeThis->asrTracePath);
                        auto tr = juce::JSON::parse (juce::File (safeThis->asrTracePath));
                        if (auto* trObj = tr.getDynamicObject())
                            root->setProperty ("progressGate", trObj->getProperty ("gate").toString());
                    }
                    out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
                    juce::Timer::callAfterDelay (300, []
                    { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
                };
                juce::Timer::callAfterDelay (500, [poll] { (*poll)(0); });
            });
        }
    }

    // --test-asrhw=<out.json>：导出「识别」硬件档位判定 —— 真实探测结果 + 注入显存的分支测试。
    // 边界一律用同一个常量算（6 GB），改了门槛这条自测仍然成立，不许写死数字。
    // 探测放在定时器里：构造函数的参数解析全部跑完才读硬件，注入值一定已生效。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-asrhw=")) continue;
        const juce::File out = a.fromFirstOccurrenceOf ("=", false, false);
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (150, [safeThis, out]
        {
            if (safeThis == nullptr) return;

            struct Case { const char* label; bool nv; juce::int64 vram; bool want; };
            const Case cases[] = {
                { "NVIDIA 8 GiB",         true,  8 * kAsrGib,     true  },
                { "NVIDIA 6 GiB (边界)",  true,  6 * kAsrGib,     true  },
                { "NVIDIA 6 GiB - 1",     true,  6 * kAsrGib - 1, false },
                { "NVIDIA 4 GiB",         true,  4 * kAsrGib,     false },
                { "非 NVIDIA 12 GiB",     false, 12 * kAsrGib,    false },
                { "无显卡",               false, 0,               false },
            };

            juce::Array<juce::var> branches;
            bool branchesOk = true;
            for (const auto& c : cases)
            {
                AsrHardware probeCase;
                probeCase.hasNvidia = c.nv; probeCase.vramBytes = c.vram; probeCase.adapter = c.label;
                const bool got = MainComponent::gpuMeetsAsrRequirements (probeCase);
                if (got != c.want) branchesOk = false;

                juce::DynamicObject::Ptr e = new juce::DynamicObject();
                e->setProperty ("case",      juce::String (c.label));
                e->setProperty ("hasNvidia", c.nv);
                e->setProperty ("vramGb",    (double) c.vram / (double) kAsrGib);
                e->setProperty ("gpuOk",     got);
                e->setProperty ("want",      c.want);
                branches.add (juce::var (e.get()));
            }

            const auto hw    = MainComponent::probeAsrHardware();
            const bool gpuOk = MainComponent::gpuMeetsAsrRequirements (hw);

            juce::DynamicObject::Ptr root = new juce::DynamicObject();
            root->setProperty ("adapter",    hw.adapter);
            root->setProperty ("hasNvidia",  hw.hasNvidia);
            root->setProperty ("vramGb",     (double) hw.vramBytes / (double) kAsrGib);
            root->setProperty ("ramGb",      (double) hw.ramBytes  / (double) kAsrGib);
            root->setProperty ("needVramGb", (double) kAsrNeedVram / (double) kAsrGib);
            root->setProperty ("fakeVramGiB", -1);
            root->setProperty ("mode",       safeThis->asrUseCpu ? "CPU" : "GPU");
            root->setProperty ("gpuOk",      gpuOk);
            root->setProperty ("decision",   gpuOk ? "GPU" : "CPU");
            root->setProperty ("summary",    MainComponent::asrHardwareText (hw));
            root->setProperty ("branches",   branches);

            const bool sane = hw.ramBytes > 0 && branchesOk
                              && MainComponent::asrHardwareText (hw).isNotEmpty()
                              && (! hw.hasNvidia || hw.vramBytes > 0);
            root->setProperty ("gate", sane ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
            juce::Timer::callAfterDelay (200, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
        break;
    }

    // --test-load=<wav> [--test-words=<json>]：调试/回归用，启动后直接载入音频与词表
    {
        juce::String testWav, testWords;
        for (const auto& a : cliArgs)
        {
            if (a.startsWith ("--test-load="))  testWav   = a.fromFirstOccurrenceOf ("=", false, false);
            if (a.startsWith ("--test-words=")) testWords = a.fromFirstOccurrenceOf ("=", false, false);
        }
        if (testWav.isNotEmpty())
        {
            juce::Component::SafePointer<MainComponent> safeThis (this);
            juce::Timer::callAfterDelay (500, [safeThis, testWav, testWords]
            {
                if (safeThis == nullptr) return;
                safeThis->importAudioFile (juce::File (testWav));
                if (testWords.isNotEmpty()) safeThis->loadWordsFromJson (juce::File (testWords));
            });
        }
    }

    // --test-select=<词下标>：调试用，载入后直接选中该词（走正常选词逻辑）
    // 可给两个：--test-select=8,30 → 选中 8 并扩到 30（长选区便于自动化验证）
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-select=")) continue;
        const auto parts = juce::StringArray::fromTokens (a.fromFirstOccurrenceOf ("=", false, false), ",", {});
        const int idx = parts[0].getIntValue();
        const int idx2 = parts.size() > 1 ? parts[1].getIntValue() : -1;
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1200, [safeThis, idx, idx2]
        {
            if (safeThis == nullptr) return;
            safeThis->selectSingleWord (idx);
            if (idx2 >= 0) safeThis->extendWordSelection (idx2);
        });
        break;
    }

    // --test-lufs：用合成信号验证「逐窗响度拉平」DSP 本体，不依赖声卡/插件。
    // 前 2 秒幅度 0.02（约 -34 dBFS）、后 2 秒幅度 0.5（约 -6 dBFS），段间差 ~28 dB；
    // 目标 -16、range=24 时要求段间差显著缩小、整体逼近目标、峰值不越上限。
    if (cliArgs.contains ("--test-lufs"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_lufs_test.json");
        const double fs = 48000.0;
        const int n = 48000 * 4;   // 4 秒
        auto makeSynth = [fs, n]() -> juce::AudioBuffer<float>
        {
            juce::AudioBuffer<float> b (1, n);
            for (int i = 0; i < n; ++i)
            {
                const double t = (double) i / fs;
                const double amp = (i < n / 2) ? 0.02 : 0.5;
                b.setSample (0, i, (float) (std::sin (2.0 * juce::MathConstants<double>::pi * 1000.0 * t) * amp));
            }
            return b;
        };

        auto bufA = makeSynth();
        const auto r = vmLoudness::normalise (bufA, fs, -16.0, 24.0, -60.0, -1.0);

        // 峰值核验
        double peak = 0.0;
        for (int i = 0; i < bufA.getNumSamples(); ++i)
            peak = juce::jmax (peak, (double) std::abs ((double) bufA.getSample (0, i)));
        const double peakDb = 20.0 * std::log10 (juce::jmax (peak, 1.0e-9));

        // 恢复路径：再处理一次后还原，逐采样比对是否与合成初值一致
        auto bufB = makeSynth();
        auto original = bufB;
        vmLoudness::normalise (bufB, fs, -16.0, 24.0, -60.0, -1.0);
        // 「恢复」在 MainComponent 层做（备份缓冲）；这里只验 DSP 不破坏长度/声道
        const bool shapeOk = bufB.getNumSamples() == original.getNumSamples()
                          && bufB.getNumChannels() == original.getNumChannels();

        // 小 range 限幅：range=3 时单窗增益不得超过 3 dB
        auto bufC = makeSynth();
        const auto rSmall = vmLoudness::normalise (bufC, fs, -16.0, 3.0, -60.0, -1.0);

        const bool spreadShrunk = r.afterSpreadDb < r.beforeSpreadDb - 6.0;
        const bool nearTarget   = std::abs (r.afterLufs - (-16.0)) < 6.0;  // 24 dB 限幅下允许一定残差
        const bool peakSafe     = peakDb <= -0.7;                            // -1 dB 上限 + 0.3 dB 余量
        const bool clampOk      = rSmall.appliedMaxDb <= 3.5;
        const bool gate = r.ok && r.windows > 2 && spreadShrunk && nearTarget
                       && peakSafe && clampOk && shapeOk;

        juce::DynamicObject::Ptr root (new juce::DynamicObject());
        root->setProperty ("beforeLufs", r.beforeLufs);
        root->setProperty ("afterLufs",  r.afterLufs);
        root->setProperty ("beforeSpread", r.beforeSpreadDb);
        root->setProperty ("afterSpread",  r.afterSpreadDb);
        root->setProperty ("appliedMax", r.appliedMaxDb);
        root->setProperty ("ceilingTrim", r.ceilingTrimDb);
        root->setProperty ("peakDb", peakDb);
        root->setProperty ("smallRangeMax", rSmall.appliedMaxDb);
        root->setProperty ("windows", r.windows);
        root->setProperty ("shapeOk", shapeOk ? 1 : 0);
        root->setProperty ("gate", gate ? "pass" : "fail");
        out.replaceWithText (juce::JSON::toString (juce::var (root), true));
        juce::Timer::callAfterDelay (300, []
        { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
    }

    // --test-audiodev：导出设备类型清单与 ASIO 驱动列表，验证 JUCE_ASIO=1 编译路径可用。
    // gate 只看类型清单里有没有 ASIO 一项（驱动台数随机器注册表变化，不做硬校验）。
    if (cliArgs.contains ("--test-audiodev"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_audiodev_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1500, [safeThis, out]
        {
            if (safeThis == nullptr) return;
            auto* self = safeThis.getComponent();
            juce::StringArray names, asioDrivers;
            for (auto* t : self->deviceManager.getAvailableDeviceTypes())
            {
                names.add (t->getTypeName());
                if (t->getTypeName() == "ASIO")
                    asioDrivers.addArray (t->getDeviceNames());
            }
            auto* curType = self->deviceManager.getCurrentDeviceTypeObject();
            juce::DynamicObject::Ptr root (new juce::DynamicObject());
            root->setProperty ("types", names.joinIntoString (";"));
            root->setProperty ("asioDrivers", asioDrivers.joinIntoString (";"));
            root->setProperty ("asioCount", asioDrivers.size());
            root->setProperty ("deviceType", curType != nullptr ? curType->getTypeName() : "");
            root->setProperty ("sampleRate", self->deviceManager.getAudioDeviceSetup().sampleRate);
            root->setProperty ("gate", names.contains ("ASIO") ? "pass" : "fail");
            out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
            juce::Timer::callAfterDelay (250, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    // --test-audiodev-pick：程序化真开一台 ASIO 驱动（列表第一台），端到端验证 ASIO 打开、
    // 采样率与缓冲区可用。ASIO 是独占的：若被别的宿主占着会返回 busy 错误——那也是有效结论，
    // gate 只认「打开成功」。测完自动回默认设备；析构里 selfTestRun 挡住落盘，不污染用户设置。
    if (cliArgs.contains ("--test-audiodev-pick"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_audiodev_pick_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1500, [safeThis, out]
        {
            if (safeThis == nullptr) return;
            auto* self = safeThis.getComponent();
            juce::String driver;
            for (auto* t : self->deviceManager.getAvailableDeviceTypes())
                if (t->getTypeName() == "ASIO")
                {
                    const auto dn = t->getDeviceNames();
                    if (! dn.isEmpty()) driver = dn[0];   // 第一台；没配 ASIO 时为空串
                    break;
                }

            juce::DynamicObject::Ptr root (new juce::DynamicObject());
            root->setProperty ("driver", driver);
            if (driver.isNotEmpty())
            {
                self->deviceManager.setCurrentAudioDeviceType ("ASIO", true);
                juce::AudioDeviceManager::AudioDeviceSetup s;
                s.outputDeviceName = driver;
                s.sampleRate = 48000.0;
                s.bufferSize = 256;
                s.inputChannels.clear();
                s.useDefaultInputChannels = false;
                s.outputChannels = 3;   // BigInteger：bit0|bit1 = 前两个输出通道
                const auto err = self->deviceManager.setAudioDeviceSetup (s, true);
                root->setProperty ("openError", err);
                const auto now = self->deviceManager.getAudioDeviceSetup();
                root->setProperty ("activeRate", now.sampleRate);
                root->setProperty ("activeBuffer", now.bufferSize);
                root->setProperty ("gate", err.isEmpty() ? "pass" : "fail");
                // 回默认设备，别把独占驱动带进退出流程
                self->deviceManager.closeAudioDevice();
                self->deviceManager.initialiseWithDefaultDevices (0, 2);
            }
            else
            {
                root->setProperty ("openError", "no ASIO type or driver");
                root->setProperty ("gate", "fail");
            }
            out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
            juce::Timer::callAfterDelay (400, []
            { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        });
    }

    if (cliArgs.contains ("--test-momentloop"))
    {
        const bool peek = cliArgs.contains ("--test-momentloop-peek");
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_momentloop_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1900, [safeThis, out, peek]
        {
            if (safeThis == nullptr || safeThis->audioBuffer == nullptr
                || safeThis->words.size() < 12) return;
            auto* self = safeThis.getComponent();
            self->selectWordRange (4, 9);
            self->commitWordSelection();
            self->applyMoment();
            const int    index      = (int) self->moments.size() - 1;
            const double segStart   = self->moments[(size_t) index].start;
            const double segEnd     = self->moments[(size_t) index].end;
            const int    s          = (int) (segStart * self->sampleRate);
            const int    e          = (int) (segEnd   * self->sampleRate);
            const double rate       = self->sampleRate;
            const int    barX       = (int) self->waveTimeToX ((segStart + segEnd) * 0.5);
            const int    bodyBottom = self->waveBody().getBottom();
            const int    hitIdx     = self->momentAtLoopBar ({ barX, bodyBottom - 6 });

            // 命中带：色条上方 9px 内要点得着；色条下方的词条行不能被抢走
            const bool bandTop    = self->momentAtLoopBar ({ barX, bodyBottom - 12 - 9 }) == hitIdx;
            const bool bandBottom = self->momentAtLoopBar ({ barX, bodyBottom - 1 })      == hitIdx;
            const bool wordRowOk  = self->momentAtLoopBar ({ barX, bodyBottom + 2 })      == -1;

            auto clickAt = [] (MainComponent* c, int px, int py)
            {
                auto& mouse = *juce::Desktop::getInstance().getMouseSource (0);
                const auto now = juce::Time::getCurrentTime();
                const juce::Point<float> pos ((float) px, (float) py);
                const juce::MouseEvent click (mouse, pos, juce::ModifierKeys::noModifiers,
                                              1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                              c, c, now, pos, now, 1, false);
                c->mouseDown (click);
            };
            struct Snap { double pos = -1.0; long long blocks = 0; int wraps = 0; };
            auto snap = [] (MainComponent* c, Snap& to)
            {
                if (c->playbackSource != nullptr)
                {
                    to.blocks = c->playbackSource->getBlocksPulled();
                    to.wraps  = c->playbackSource->getLoopWraps();
                    to.pos    = c->playbackSource->getCurrentSec();
                }
            };
            struct St
            {
                long long lb1 = 0, lb2 = 0;    // 循环期间的取块数（>0 且增长 = 声卡在拉数据）
                int       wraps = 0;           // 循环期间的回绕次数
                double    p1 = -1.0, p2 = -1.0;// 循环期间的播放头（必须一直待在段内）
                long long nb = 0;              // 取消后普通试听的取块数
                int       nwraps = 0;          // 普通试听不该回绕
                bool started = false, cancelled = false, playingAfter = false;
                // 从段前整段播入武装段（循环陷阱）：应驻留在段内并回绕，不越过段尾
                bool trapPlaying = false, trapArmed = false, trapInSeg = false;
                int  trapWraps = 0;
                double trapPosA = -1.0, trapPosB = -1.0;
            };
            auto st = std::make_shared<St>();

            clickAt (self, barX, bodyBottom - 6);
            st->started = self->playing.load() && self->loopingMoment == index;

            if (peek)
            {
                juce::Timer::callAfterDelay (250, [self] { if (self->playing.load()) self->repaint(); });
                return;
            }

            // 先让音频线程真跑一阵：取块数在涨 = 声卡确实在拉数据，wraps>0 = 确实回绕过
            // 采样窗口按这段的长度算：至少跑满两圈，否则「没回绕」只是采样太早，测不出真相
            const int lapMs  = juce::jlimit (300, 6000, (int) ((segEnd - segStart) * 1000.0));
            const int lap2Ms = 450 + 2 * lapMs + 400;
            juce::Timer::callAfterDelay (450, [safeThis, snap, st]
            {
                if (safeThis == nullptr) return;
                Snap a; snap (safeThis.getComponent(), a);
                st->lb1 = a.blocks; st->p1 = a.pos;
            });
            juce::Timer::callAfterDelay (lap2Ms, [safeThis, snap, st]
            {
                if (safeThis == nullptr) return;
                Snap b; snap (safeThis.getComponent(), b);
                st->lb2 = b.blocks; st->wraps = b.wraps; st->p2 = b.pos;
            });
            juce::Timer::callAfterDelay (lap2Ms + 150, [safeThis, clickAt, st, barX, bodyBottom]
            {
                if (safeThis == nullptr) return;
                auto* c = safeThis.getComponent();
                clickAt (c, barX, bodyBottom - 6);      // 再点同一条 = 取消循环
                st->cancelled = ! c->playing.load() && c->loopingMoment == -1;
                c->playSelection();                      // 取消后普通试听必须还能播、且不循环
            });

            // 阶段二：先从段前起播，验证「从选区外播进武装段就驻留循环」。
            // 起播点在段前 0.4s，等待「走完这段路 + 1.3 个循环长度」后取样（越过首次回绕）。
            const double ph     = juce::jmax (0.0, segStart - 0.4);
            const double travel = juce::jmax (0.0, segStart - ph);
            const int    trapWaitMs = (int) ((travel + 1.3 * (segEnd - segStart)) * 1000.0) + 300;

            juce::Timer::callAfterDelay (lap2Ms + 700, [safeThis, snap, st, clickAt,
                                                        barX, bodyBottom, index, ph]
            {
                if (safeThis == nullptr) return;
                auto* c = safeThis.getComponent();
                Snap n; snap (c, n);
                st->nb = n.blocks; st->nwraps = n.wraps;
                st->playingAfter = c->playing.load();

                // 再武装一次，然后从段前整段播放：应播进段内并驻留
                c->stopPlayback();                       // 停播不清武装态，此刻仍是 -1
                clickAt (c, barX, bodyBottom - 6);       // 这一下重新武装
                st->trapArmed = c->loopingMoment == index;
                c->playheadSec = ph;
                c->playAll();
                st->trapPlaying = c->playing.load();
            });

            // 阶段三：取样 + 离线探针核对陷阱回绕，然后落盘退出
            juce::Timer::callAfterDelay (lap2Ms + 700 + trapWaitMs,
                [safeThis, out, hitIdx, index, s, e, rate, segStart, segEnd, snap, st, ph,
                 bandTop, bandBottom, wordRowOk]
            {
                if (safeThis == nullptr) return;
                auto* c = safeThis.getComponent();

                if (c->playbackSource != nullptr)
                {
                    Snap t; snap (c, t);
                    st->trapPosB  = t.pos;
                    st->trapWraps = t.wraps;
                }
                st->trapInSeg = st->trapPosB >= segStart - 0.05
                             && st->trapPosB <= segEnd + 0.05;

                // 回绕的数学再单独核一遍（不依赖声卡）：跨过段尾应回到段内的正确位置
                SelectedRangeSource probe (*c->audioBuffer, s, e - s, rate, {}, 512);
                probe.setLooping (true);
                probe.prepareToPlay (512, rate);
                juce::AudioBuffer<float> block (2, (e - s) + 137);
                probe.getNextAudioBlock (juce::AudioSourceChannelInfo (&block, 0, block.getNumSamples()));
                const double wrapped = probe.getCurrentSec();
                const bool boundary = wrapped >= segStart && wrapped < segEnd
                                   && std::abs (wrapped - (s + 137) / rate) < 1.0 / rate;

                // 陷阱探针：从段前起播、不设 loop，只设 trap。跨过段尾必须回段首驻留，
                // 且永远不越过段尾、不触发 onFinished。
                bool trapProbeFinished = false;
                const int ps   = (int) (ph * rate);
                const int len  = juce::jmax (1, c->audioBuffer->getNumSamples() - ps);
                const int trapB = s - ps;
                const int trapE = e - ps;
                SelectedRangeSource tprobe (*c->audioBuffer, ps, len, rate, {}, 512);
                tprobe.onFinished = [&trapProbeFinished] { trapProbeFinished = true; };
                tprobe.setLoopTrap (trapB, trapE);
                tprobe.prepareToPlay (512, rate);
                juce::AudioBuffer<float> tb (2, 512);
                bool   tOverrun = false;
                double tEndPos  = 0.0;
                // 先走到段首，再跑满两圈余量，块数向上取整
                const long long needSamples = (long long) trapB
                                            + 2LL * (long long) (trapE - trapB) + 2 * 512;
                const int needBlocks = (int) (needSamples / 512) + 1;
                for (int bi = 0; bi < needBlocks; ++bi)
                {
                    tprobe.getNextAudioBlock (juce::AudioSourceChannelInfo (&tb, 0, 512));
                    const double rel = tprobe.getCurrentSec() * rate - ps;
                    if (rel >= (double) trapE) tOverrun = true;
                    tEndPos = rel;
                }
                const int  tWraps = tprobe.getLoopWraps();
                const bool trapOk = ! trapProbeFinished && ! tOverrun && tWraps >= 1
                                 && tEndPos >= (double) trapB && tEndPos < (double) trapE;

                const bool pumping = st->lb2 > st->lb1;                // 声卡在拉数据
                const bool looped  = st->wraps > 0;                    // 循环里确实回绕过
                const bool inRange = st->p1 >= segStart - 0.05 && st->p1 <= segEnd + 0.05
                                  && st->p2 >= segStart - 0.05 && st->p2 <= segEnd + 0.05;
                const bool normal  = st->playingAfter && st->nb > 0
                                  && st->nwraps == 0;                  // 取消后普通播放不循环
                const bool trapRun = st->trapArmed && st->trapPlaying
                                  && st->trapInSeg && st->trapWraps >= 1;

                juce::String dev = "none";
                if (auto* d = c->deviceManager.getCurrentAudioDevice()) dev = d->getName();

                juce::DynamicObject::Ptr result (new juce::DynamicObject());
                result->setProperty ("hit", hitIdx);
                result->setProperty ("started", st->started);
                result->setProperty ("bandTop", bandTop);
                result->setProperty ("bandBottom", bandBottom);
                result->setProperty ("wordRowOk", wordRowOk);
                result->setProperty ("device", dev);
                result->setProperty ("segStart", segStart);
                result->setProperty ("segEnd", segEnd);
                result->setProperty ("blocksA", st->lb1);
                result->setProperty ("blocksB", st->lb2);
                result->setProperty ("blocksAfterCancel", st->nb);
                result->setProperty ("wraps", st->wraps);
                result->setProperty ("posA", st->p1);
                result->setProperty ("posB", st->p2);
                result->setProperty ("cancelled", st->cancelled);
                result->setProperty ("normalAfterCancel", normal);
                result->setProperty ("wrapped", wrapped);
                result->setProperty ("boundary", boundary);
                result->setProperty ("trapArmed", st->trapArmed);
                result->setProperty ("trapPlaying", st->trapPlaying);
                result->setProperty ("trapPos", st->trapPosB);
                result->setProperty ("trapRunWraps", st->trapWraps);
                result->setProperty ("trapInSeg", st->trapInSeg);
                result->setProperty ("trapProbeWrap", tWraps);
                result->setProperty ("trapProbeOverrun", tOverrun);
                result->setProperty ("trapProbeFinished", trapProbeFinished);
                result->setProperty ("trapOk", trapOk);
                result->setProperty ("gate", (hitIdx == index && st->started && bandTop && bandBottom
                                              && wordRowOk && pumping && looped && inRange
                                              && st->cancelled && normal && boundary
                                              && trapRun && trapOk)
                                             ? "pass" : "fail");
                out.replaceWithText (juce::JSON::toString (juce::var (result.get()), true));
                c->stopPlayback();
                juce::Timer::callAfterDelay (250, []
                { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
            });

        });
    }

    // --test-playall：调试用，延迟触发 playAll()（整段播放），2s 后导出播放头位置再退出。
    // 播放头明显离开 0 → 整段链路在推进（空格键走的是同一函数）。
    if (cliArgs.contains ("--test-playall"))
    {
        // 可选：先程序化应用一段，再整段播放，验证「已应用段在整段播放里挂上效果」
        int   mf = -1, ml = -1;
        float mg = 0.0f;
        juce::String plugKw;
        for (const auto& a : cliArgs)
        {
            if (a.startsWith ("--test-playall-plugin="))
                plugKw = a.fromFirstOccurrenceOf ("=", false, false);

            if (! a.startsWith ("--test-playall-moment=")) continue;
            const auto parts = juce::StringArray::fromTokens (
                a.fromFirstOccurrenceOf ("=", false, false), ",", {});
            if (parts.size() >= 2) { mf = parts[0].getIntValue(); ml = parts[1].getIntValue(); }
            if (parts.size() >= 3) mg = (float) parts[2].getDoubleValue();
        }

        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1500, [safeThis, mf, ml, mg, plugKw]
        {
            if (safeThis == nullptr) return;

            if (mf >= 0 && mf <= ml && ml < (int) safeThis->words.size())
            {
                BakedMoment m;
                m.firstWord = mf;
                m.lastWord  = ml;
                m.start     = safeThis->words[(size_t) mf].start;
                m.end       = safeThis->words[(size_t) ml].end;
                m.applied   = true;
                m.gainDb    = mg;

                if (plugKw.isNotEmpty())
                {
                    for (const auto& d : safeThis->knownPluginList.getTypes())
                        if (d.name.containsIgnoreCase (plugKw))
                        {
                            m.slots[0].name       = d.name;
                            m.slots[0].identifier = d.createIdentifierString();
                            break;
                        }
                }

                safeThis->moments.push_back (m);
            }
            safeThis->loopingMoment = -1;   // 自检种子：不默认武装任何循环段

            safeThis->playAll();
        });
        juce::Timer::callAfterDelay (3500, [safeThis]
        {
            if (safeThis == nullptr) return;
            juce::DynamicObject::Ptr root = new juce::DynamicObject ();
            root->setProperty ("playing", safeThis->playing.load() ? 1 : 0);
            root->setProperty ("playheadSec", safeThis->playheadSec);
            root->setProperty ("total", safeThis->thumbnail.getTotalLength());
            root->setProperty ("moments", (int) safeThis->moments.size());
            root->setProperty ("layers", safeThis->lastTimelineLayers);
            root->setProperty ("plugins", safeThis->lastTimelinePlugins);
            const juce::File out (juce::File::getSpecialLocation (juce::File::tempDirectory)
                                      .getChildFile ("vm_playall_test.json"));
            out.replaceWithText (juce::JSON::toString (juce::var (root), true));
            juce::JUCEApplication::getInstance ()->systemRequestedQuit();
        });
    }

    // --test-timeline=<wav> [--test-timeline-plugin=<关键字>]：离线校核整段播放的分段套效果
    // （区间内套用、区间外干声、跨区间正确切换；带插件时再核对插件确实在处理波形）
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-timeline=")) continue;
        const juce::File wav (a.fromFirstOccurrenceOf ("=", false, false));

        juce::String kw;
        juce::File outFile;
        for (const auto& b : cliArgs)
        {
            if (b.startsWith ("--test-timeline-plugin="))
                kw = b.fromFirstOccurrenceOf ("=", false, false);
            if (b.startsWith ("--test-timeline-out="))
                outFile = juce::File (b.fromFirstOccurrenceOf ("=", false, false));
        }

        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (900, [safeThis, wav, kw, outFile]
        {
            if (safeThis != nullptr) safeThis->runTimelineCheck (wav, kw, outFile);
        });
        break;
    }

    // --test-wordedit=<first,last,text> [--test-wordedit-out=<json>]：改词自检（标点是否错位）
    // 跑完把词/标点对位写 JSON 后退出，供脚本核对
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-wordedit=")) continue;

        juce::String outPath;
        for (const auto& b : cliArgs)
            if (b.startsWith ("--test-wordedit-out="))
                outPath = b.fromFirstOccurrenceOf ("=", false, false);

        const auto arg   = a.fromFirstOccurrenceOf ("=", false, false);
        const auto parts = juce::StringArray::fromTokens (arg, ",", {});
        if (parts.size() >= 2)
        {
            const int first = parts[0].getIntValue();
            const int last  = parts[1].getIntValue();
            const auto txt  = parts.size() > 2 ? parts[2] : juce::String ("x");

            juce::Component::SafePointer<MainComponent> safeThis (this);
            juce::Timer::callAfterDelay (1600, [safeThis, first, last, txt, outPath]
            {
                if (safeThis == nullptr) return;
                safeThis->applyWordEdit (first, last, txt);

                if (outPath.isNotEmpty())
                {
                    juce::Array<juce::var> arr;
                    for (size_t i = 0; i < safeThis->words.size(); ++i)
                    {
                        juce::DynamicObject::Ptr o = new juce::DynamicObject ();
                        o->setProperty ("i", (int) i);
                        o->setProperty ("w", safeThis->words[i].text);
                        o->setProperty ("p", i < safeThis->wordPunct.size() ? safeThis->wordPunct[i] : juce::String());
                        arr.add (juce::var (o));
                    }
                    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
                    root->setProperty ("words", (int) safeThis->words.size());
                    root->setProperty ("punct", (int) safeThis->wordPunct.size());
                    root->setProperty ("items", arr);
                    root->setProperty ("phrases", (int) safeThis->phrases.size());
                    juce::File (outPath).replaceWithText (juce::JSON::toString (juce::var (root), true));
                }

                juce::JUCEApplication::getInstance()->systemRequestedQuit();
            });
        }
        break;
    }

    // --test-chain=<out.json>：验证"切段回载插件链"（需配合 --test-load/--test-words）
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-chain=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2200, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runChainRestoreSelfTest (out);
        });
        break;
    }

    // --test-clickrestore=<out.json>：模拟用户「单击回已应用段」，验证仅放光标也回载插件与参数。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-clickrestore=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2400, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runClickRestoreSelfTest (out);
        });
        break;
    }

    // --test-tierclick=<out.json>：档位在按钮内右侧之后，验证那块坐标仍归「识别」按钮
    // （命中测试落回按钮 + 合成右键真能弹出档位菜单）。写 %TEMP%\vm_tierclick_test.json。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-tierclick=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1800, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runTierClickSelfTest (out);
        });
        break;
    }

    // --test-vmp=<out.json>：.vmp 工程往返自检（存 → 清空界面 → 打开 → 逐项比对）。
    // 必须配 --test-load + --test-words（≥20 词）。写 %TEMP%\vm_vmp_test.json。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-vmp=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2200, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runProjectSelfTest (out);
        });
        break;
    }

    // --test-instancereuse=<out.json>：验证清槽/切段时插件实例进退休池被复用而非真正销毁
    // （规避 iZotope/iZRelay 反复 new/delete 崩溃）。写 %TEMP%\vm_instancereuse_test.json。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-instancereuse=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2200, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runInstanceReuseSelfTest (out);
        });
        break;
    }

    // --test-remove=<out.json>：验证「无选区（单击放光标）时按移除也能删掉光标所在那一段」。
    // 写 %TEMP%\vm_remove_test.json。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-remove=")) continue;
        const juce::File out (a.fromFirstOccurrenceOf ("=", false, false));
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (2200, [safeThis, out]
        {
            if (safeThis != nullptr) safeThis->runRemoveSelfTest (out);
        });
        break;
    }

    // --test-search=<out.json>：验证搜索「命中即高亮 + 光标/播放指针跳到第一处 + Enter 跳下一处」。
    // 需配 --test-words 载入词表。用测试词表里的「梦想成真」查询。
    if (cliArgs.contains ("--test-search"))
    {
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_search_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1400, [safeThis, out]
        {
            if (safeThis == nullptr || safeThis->words.empty()) return;

            // setText 不会触发 onTextChange（只有用户键入才触发），显式走一次搜索
            safeThis->searchBox.setText (juce::String::fromUTF8 ("梦想成真"));
            safeThis->applySearch (true);

            juce::DynamicObject::Ptr root = new juce::DynamicObject ();
            const int n0 = safeThis->getSearchMatchCount();
            const int firstWord = n0 > 0 ? safeThis->searchMatches[0].first : -1;

            // —— 输入即搜的三件事（此刻 caretWord / playheadSec 指向第一处）——
            const bool caretAtFirst   = (safeThis->caretWord == firstWord);
            const bool playheadAtFirst = firstWord >= 0
                && std::abs (safeThis->playheadSec - safeThis->words[(size_t) firstWord].start) < 1e-6;
            const bool activeIsZero   = (safeThis->getSearchActiveIndex() == 0);
            const bool firstFlagged   = firstWord >= 0 && safeThis->isWordSearchMatch (firstWord);

            root->setProperty ("matchCount", n0);
            root->setProperty ("firstMatchWord", firstWord);
            root->setProperty ("caretAtFirst", caretAtFirst);
            root->setProperty ("playheadAtFirst", playheadAtFirst);
            root->setProperty ("activeMatchZero", activeIsZero);
            root->setProperty ("firstMatchFlagged", firstFlagged);

            // Enter → 第二处
            safeThis->stepSearchMatch (1);
            const int secondWord = safeThis->getSearchMatchCount() > 1
                                     ? safeThis->searchMatches[1].first : -1;
            const bool afterEnterIsSecond = (safeThis->caretWord == secondWord
                                             && safeThis->getSearchActiveIndex() == 1);
            root->setProperty ("afterEnterWord", safeThis->caretWord);
            root->setProperty ("afterEnterIsSecond", afterEnterIsSecond);

            // Shift+Enter → 回第一处
            safeThis->stepSearchMatch (-1);
            const bool afterBackIsFirst = (safeThis->caretWord == firstWord
                                           && safeThis->getSearchActiveIndex() == 0);
            root->setProperty ("afterBackWord", safeThis->caretWord);
            root->setProperty ("afterBackIsFirst", afterBackIsFirst);

            const bool gate = n0 > 1 && firstWord >= 0
                && caretAtFirst && playheadAtFirst && activeIsZero && firstFlagged
                && afterEnterIsSecond && afterBackIsFirst;
            root->setProperty ("gate", gate ? "pass" : "fail");

            out.replaceWithText (juce::JSON::toString (juce::var (root), true));
            juce::Timer::callAfterDelay (250, []
            {
                juce::JUCEApplication::getInstance()->systemRequestedQuit();
            });
        });
    }

    // --test-search-play：验证「搜索定位后，焦点还停在搜索框里按空格」也能播放 / 再按停止。
    // 老毛病：按键被 TextEditor 吃掉、根本不冒泡到 MainComponent::keyPressed，于是空格只在搜索框
    // 里插了个空格，什么都不播。现在由 SearchEditor::keyPressed 接住空格转给播放。
    if (cliArgs.contains ("--test-search-play"))
    {
        // --test-search-play-hold：第一下空格后不退出、也不按第二下，画面停在播放中，便于截图确认
        const bool hold = cliArgs.contains ("--test-search-play-hold");
        const juce::File out = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                   .getChildFile ("vm_search_play_test.json");
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (1400, [safeThis, out, hold]
        {
            if (safeThis == nullptr || safeThis->words.size() < 3) return;

            const auto q = safeThis->words[(size_t) 1].text;   // 拿词表第 2 个词当查询，免命令行传中文
            safeThis->searchBox.setText (q);
            safeThis->applySearch (true);

            // setText 之后 JUCE 会异步补投一次 onTextChange，它会经 gotoSearchMatch →
            // setCursorWord 停掉播放。等它落地再按空格，测出来的才是"用户打完字按空格"。
            juce::Timer::callAfterDelay (700, [safeThis, out, q, hold]
            {
                if (safeThis == nullptr) return;

                juce::DynamicObject::Ptr root = new juce::DynamicObject();
                const int caret = safeThis->caretWord;
                const double wordStart = caret >= 0 ? safeThis->words[(size_t) caret].start : -1.0;

                root->setProperty ("query", q);
                root->setProperty ("matchCount", safeThis->getSearchMatchCount());
                root->setProperty ("caretWord", caret);
                root->setProperty ("playheadAfterGoto", safeThis->playheadSec);
                root->setProperty ("wordStart", wordStart);
                root->setProperty ("cleanBeforeSpace", safeThis->searchBox.getText() == q);

                // 空格按在搜索框上（用户此刻的真实状态）
                const bool eaten = safeThis->searchBox.keyPressed (juce::KeyPress (juce::KeyPress::spaceKey));
                root->setProperty ("spaceHandledBySearchBox", eaten);
                root->setProperty ("playingAfterFirstSpace", safeThis->playing.load());

                juce::Timer::callAfterDelay (700, [safeThis, root, out, q, eaten, caret, wordStart, hold]
                {
                    if (safeThis == nullptr) return;

                    const bool midway = safeThis->playing.load();
                    root->setProperty ("playingMidway", midway);
                    root->setProperty ("playheadMidway", safeThis->playheadSec);
                    root->setProperty ("advanced", safeThis->playheadSec > wordStart + 0.15);

                    if (hold)
                    {
                        root->setProperty ("gate", "hold");
                        out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
                        return;
                    }

                    safeThis->searchBox.keyPressed (juce::KeyPress (juce::KeyPress::spaceKey));
                    root->setProperty ("playingAfterSecondSpace", safeThis->playing.load());
                    root->setProperty ("searchTextStillClean", safeThis->searchBox.getText() == q);

                    const bool gate = safeThis->getSearchMatchCount() > 0 && caret >= 0
                        && std::abs ((double) root->getProperty ("playheadAfterGoto") - wordStart) < 1e-6
                        && eaten && midway && (bool) root->getProperty ("advanced")
                        && ! (bool) root->getProperty ("playingAfterSecondSpace")
                        && (bool) root->getProperty ("searchTextStillClean")
                        && (bool) root->getProperty ("cleanBeforeSpace");
                    root->setProperty ("gate", gate ? "pass" : "fail");

                    out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
                    juce::Timer::callAfterDelay (250, []
                    { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
                });
            });
        });
    }

    // --test-layout=<out.json>,<窗口宽>,<窗口高>：机架自适应自检，导出各控件矩形后退出。
    // 窗口尺寸省略时沿用默认尺寸；给了尺寸就在导出前 setSize，覆盖最大化与缩小两档。
    for (const auto& a : cliArgs)
    {
        if (! a.startsWith ("--test-layout=")) continue;
        const auto spec = a.fromFirstOccurrenceOf ("=", false, false);
        const auto parts = juce::StringArray::fromTokens (spec, ",", "");
        const juce::File out (parts[0]);
        const int wantW = parts.size() > 1 ? parts[1].getIntValue() : 0;
        const int wantH = parts.size() > 2 ? parts[2].getIntValue() : 0;

        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::Timer::callAfterDelay (900, [safeThis, out, wantW, wantH]
        {
            if (safeThis == nullptr) return;
            if (wantW > 0 && wantH > 0)
                if (auto* top = safeThis->getTopLevelComponent())
                    top->setSize (wantW, wantH);

            auto rectVar = [] (const juce::Component& c)
            {
                juce::DynamicObject::Ptr r (new juce::DynamicObject());
                r->setProperty ("x", c.getX());
                r->setProperty ("y", c.getY());
                r->setProperty ("w", c.getWidth());
                r->setProperty ("h", c.getHeight());
                return juce::var (r.get());
            };

            juce::DynamicObject::Ptr root (new juce::DynamicObject());
            juce::Array<juce::var> slots;
            for (auto& b : safeThis->slotButtons) slots.add (rectVar (b));
            root->setProperty ("slots", juce::var (slots));
            // 槽位左侧的禁用小开关：矩形要够点、不能被槽位按钮压住，中心点必须命中自己
            juce::Array<juce::var> bypasses;
            int bypassHits = 0, bypassUsable = 0;
            for (int i = 0; i < 6; ++i)
            {
                bypasses.add (rectVar (safeThis->bypassButtons[i]));
                const auto c = safeThis->bypassButtons[i].getBounds().getCentre();
                if (safeThis->getComponentAt (c) == &safeThis->bypassButtons[i]) ++bypassHits;
                if (safeThis->bypassButtons[i].getWidth() >= 12
                    && safeThis->bypassButtons[i].getHeight() >= 12
                    && ! safeThis->bypassButtons[i].getBounds().intersects
                            (safeThis->slotButtons[i].getBounds()))
                    ++bypassUsable;
            }
            root->setProperty ("bypass",      juce::var (bypasses));
            root->setProperty ("bypassHits",  bypassHits);
            root->setProperty ("bypassUsable", bypassUsable);
            root->setProperty ("gate", (bypassHits == 6 && bypassUsable == 6) ? "pass" : "fail");
            root->setProperty ("level", rectVar (safeThis->levelSlider));
            root->setProperty ("pan",   rectVar (safeThis->panSlider));
            root->setProperty ("apply", rectVar (safeThis->applyButton));
            root->setProperty ("search", rectVar (safeThis->searchBox));
            root->setProperty ("wordViewport", rectVar (safeThis->wordViewport));
            // 命中测试：搜索框中心点实际命中的组件是否为搜索框自身（排查被标题 Label 遮挡）
            {
                const auto c = safeThis->searchBox.getBounds().getCentre();
                auto* hit = safeThis->getComponentAt (c);
                root->setProperty ("searchHit", hit == &safeThis->searchBox);
            }
            root->setProperty ("main",  rectVar (*safeThis));
            out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));

            juce::Timer::callAfterDelay (250, []
            {
                juce::JUCEApplication::getInstance()->systemRequestedQuit();
            });
        });
        break;
    }

}

void MainComponent::runProjectSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([]
        {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit();
        });
    };

    if (audioBuffer == nullptr || words.size() < 20)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("需配 --test-load + --test-words（≥20 词）"));
        finish();
        return;
    }

    const juce::File projDir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                                 .getChildFile ("vm_vmp_probe");
    projDir.createDirectory();
    const juce::File vmp = projDir.getChildFile ("自检工程.vmp");
    if (vmp.existsAsFile()) vmp.deleteFile();
    // 早期版本会把音频拷进工程目录：先清掉历史残留，否则「不该再拷」这条会被老文件糊过去
    const juce::File staleCopy = projDir.getChildFile (currentAudioFile.getFileName());
    if (staleCopy.existsAsFile()) staleCopy.deleteFile();

    // ---- 造一份「正在工作」的状态：槽 1 装插件，两段已应用记录 ----
    juce::PluginDescription desc;
    for (const auto& d : knownPluginList.getTypes())
    {
        if (! d.name.containsIgnoreCase ("API-2500")) continue;
        desc = d;
        break;
    }
    if (desc.name.isEmpty())
    {
        root->setProperty ("error", juce::String::fromUTF8 ("找不到 API-2500 测试插件"));
        finish();
        return;
    }

    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
    juce::String err;
    auto inst = pluginFormatManager.createPluginInstance (desc, rate, 512, err);
    if (inst == nullptr)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("测试插件实例创建失败"));
        finish();
        return;
    }
    inst->enableAllBuses();
    inst->setPlayConfigDetails (2, 2, rate, 512);
    inst->prepareToPlay (rate, 512);

    auto& rackSlot = current.slots[0];
    rackSlot.instance   = std::move (inst);
    rackSlot.name       = desc.name;
    rackSlot.identifier = desc.createIdentifierString();
    updateSlotButtonText (0);

    SlotSnapshot snap;
    snap.name       = rackSlot.name;
    snap.identifier = rackSlot.identifier;
    rackSlot.instance->getStateInformation (snap.state);

    BakedMoment m0;
    m0.firstWord = 4;   m0.lastWord = 9;
    m0.start = words[4].start;   m0.end = words[9].end;
    m0.gainDb = -3.0f;  m0.pan = 0.25f;   m0.applied = true;
    m0.slots[0] = snap;

    BakedMoment m1;
    m1.firstWord = 12;  m1.lastWord = 16;
    m1.start = words[12].start;  m1.end = words[16].end;
    m1.gainDb = 1.5f;   m1.pan = -0.5f;   m1.applied = true;

    moments.clear();
    moments.push_back (m0);
    moments.push_back (m1);

    current.gainDb = m0.gainDb;
    current.pan    = m0.pan;
    chainMomentFirst = m0.firstWord;
    chainMomentLast  = m0.lastWord;

    const int wantWords = (int) words.size();
    const juce::String wantText = transcriptText;

    // ---- 存 ----
    juce::String saveErr;
    const bool saved = writeProjectFile (vmp, saveErr);
    // 音频该留在原处：工程目录里不该多出它的副本（工程目录和音频目录本来就不同）
    const bool noAudioCopy = ! projDir.getChildFile (currentAudioFile.getFileName()).existsAsFile();
    root->setProperty ("saved", saved ? 1 : 0);
    root->setProperty ("noAudioCopy", noAudioCopy ? 1 : 0);
    if (saveErr.isNotEmpty()) root->setProperty ("saveError", saveErr);

    // ---- 清干净，模拟重开一遍程序 ----
    moments.clear();
    loopingMoment = -1;        // 清场：武装的循环段一并撤掉
    words.clear();
    wordPunct.clear();
    transcriptText = {};
    for (auto& sc : current.slots) releaseSlot (sc, true);
    current = Moment {};
    invalidateChainLink();
    currentProjectFile = {};

    // ---- 打开并逐项比对 ----
    const bool opened = loadProjectFile (vmp);

    root->setProperty ("opened", opened ? 1 : 0);
    const bool wordsBack = (int) words.size() == wantWords;
    const bool textBack  = transcriptText == wantText;
    const bool momentsBack = (int) moments.size() == 2;
    const bool punctBack = ! words.empty() && wordPunct.size() == words.size();
    const bool gainBack = moments.size() == 2
                          && std::abs (moments[0].gainDb - (-3.0f)) < 0.01f
                          && std::abs (moments[0].pan - 0.25f) < 0.01f
                          && std::abs (moments[1].gainDb - 1.5f) < 0.01f
                          && std::abs (moments[1].pan - (-0.5f)) < 0.01f;
    const bool rackBack = current.slots[0].instance != nullptr
                          && current.slots[0].identifier == snap.identifier;

    int gotState = 0;
    if (current.slots[0].instance != nullptr)
    {
        juce::MemoryBlock st;
        current.slots[0].instance->getStateInformation (st);
        gotState = (int) st.getSize();
    }

    root->setProperty ("wordsBack", wordsBack ? 1 : 0);
    root->setProperty ("textBack", textBack ? 1 : 0);
    root->setProperty ("momentsBack", momentsBack ? 1 : 0);
    root->setProperty ("punctBack", punctBack ? 1 : 0);
    root->setProperty ("gainPanBack", gainBack ? 1 : 0);
    root->setProperty ("rackBack", rackBack ? 1 : 0);
    root->setProperty ("rackStateSaved", (int) snap.state.getSize());
    root->setProperty ("rackStateRead", gotState);

    // 「保存」右键得真的弹出「另存为…」菜单——这条交互是新加的，退化成直接起文件框没人会发现。
    // 仍旧喂合成事件：OS 级右键在自动化环境里不可信，弹层又是独立顶层窗口，截图拍不到。
    bool saveMenuOpened = false;
    {
        const int menuMidX = saveButton.getWidth() / 2;
        const int menuMidY = saveButton.getHeight() / 2;
        auto& menuSrc = *juce::Desktop::getInstance().getMouseSource (0);
        const auto menuNow = juce::Time::getCurrentTime();
        const juce::MouseEvent menuEv (menuSrc,
                                       juce::Point<float> ((float) menuMidX, (float) menuMidY),
                                       juce::ModifierKeys (juce::ModifierKeys::rightButtonModifier),
                                       1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                       &saveButton, &saveButton, menuNow,
                                       juce::Point<float> ((float) menuMidX, (float) menuMidY),
                                       menuNow, 1, false);
        saveButton.mouseDown (menuEv);   // MenuButton::mouseDown -> onMenu -> saveMenu()

        if (auto* mm = juce::ModalComponentManager::getInstance())
        {
            saveMenuOpened = (mm->getNumModalComponents() > 0);
            mm->cancelAllModalComponents();   // 回调拿到 0，不会真去开文件框
        }
    }
    root->setProperty ("saveMenuOpened", saveMenuOpened ? 1 : 0);

    // 音频不在原位 → 必须弹框请用户重新导入，而且界面一个字都不许改：
    // 词表时间戳全指着那份音频，半载入比不载入更坑。做法是把工程的 audioPath 改到别处再打开。
    const juce::String heldText = transcriptText;
    const int heldWords = (int) words.size();
    const juce::File brokenDir = projDir.getChildFile ("缺音频");
    brokenDir.createDirectory();
    const juce::File brokenVmp = brokenDir.getChildFile ("缺音频.vmp");
    if (brokenVmp.existsAsFile()) brokenVmp.deleteFile();

    auto brokenVar = juce::JSON::parse (vmp);
    if (auto* bo = brokenVar.getDynamicObject())
    {
        bo->setProperty ("audioPath", projDir.getChildFile ("压根没有这个音频.wav").getFullPathName());
        brokenVmp.replaceWithText (juce::JSON::toString (juce::var (bo), true));
    }

    const bool openedBroken = brokenVmp.existsAsFile() && loadProjectFile (brokenVmp);

    // AlertWindow 走的是 AsyncUpdater，要等消息循环下一拍才挂成模态，当场数一定是 0。
    // 所以延后再数（最多 20 拍兜个空），数完一律关掉弹框，别挡住退出。
    juce::Component::SafePointer<MainComponent> safeThis (this);
    struct Deferred { int tries = 0; bool notice = false; };
    auto st = std::make_shared<Deferred>();
    auto checkModal = std::make_shared<std::function<void()>>();
    *checkModal = [safeThis, st, checkModal, report, root, outFile,
                   saved, noAudioCopy, opened, wordsBack, textBack, momentsBack, punctBack,
                   gainBack, rackBack, gotState, saveMenuOpened, openedBroken, heldText, heldWords]
    {
        if (auto* mm = juce::ModalComponentManager::getInstance())
            if (mm->getNumModalComponents() > 0)
                st->notice = true;

        if (! st->notice && ++st->tries < 20)
        {
            juce::MessageManager::callAsync (*checkModal);   // checkModal 自引用：收尾即退出，不留干净
            return;
        }
        if (auto* mm = juce::ModalComponentManager::getInstance())
            mm->cancelAllModalComponents();

        const bool uiUntouched = (! openedBroken) && safeThis != nullptr
                                 && safeThis->transcriptText == heldText
                                 && (int) safeThis->words.size() == heldWords;
        root->setProperty ("audioMissingNotice", st->notice ? 1 : 0);
        root->setProperty ("uiUntouched", uiUntouched ? 1 : 0);

        // 参数状态只要求「取回一份非空状态」：插件重新序列化时字节数不保证一模一样
        const bool ok = saved && noAudioCopy && opened && wordsBack && textBack
                        && momentsBack && punctBack && gainBack && rackBack && gotState > 0
                        && saveMenuOpened && st->notice && uiUntouched;
        root->setProperty ("gate", ok ? "pass" : "fail");
        outFile.replaceWithText (juce::JSON::toString (report, true));
        if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit();
    };
    juce::MessageManager::callAsync (*checkModal);
}
// 自检：两版固定档位后「识别」按钮应为纯文字按钮——无档位子件、无右键菜单、整块可点透。
// ① 按钮文字只有「识别」且居中不被裁；② 不再挂载档位 Label；③ 按钮中央命中测试落回按钮本身。
void MainComponent::runTierClickSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([]
        {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit();
        });
    };

    const bool labelVisible = asrModeLabel.isVisible();
    const bool parented    = (asrModeLabel.getParentComponent() == static_cast<juce::Component*> (&asrButton));
    const bool textIsAsr   = (asrButton.getButtonText() == juce::String::fromUTF8 ("识别"));

    // 命中测试取按钮正中：整块按钮必须可点，不能再被任何子件挡住。
    const int cx = asrButton.getWidth() / 2;
    const int cy = asrButton.getHeight() / 2;
    juce::Component* hit = asrButton.getComponentAt (juce::Point<int> (cx, cy));
    const bool hitButton = (hit == static_cast<juce::Component*> (&asrButton));

    root->setProperty ("labelVisible", labelVisible ? 1 : 0);
    root->setProperty ("parentedToButton", parented ? 1 : 0);
    root->setProperty ("buttonText", asrButton.getButtonText());
    root->setProperty ("hitIsButton", hitButton ? 1 : 0);
    root->setProperty ("asrButtonW", asrButton.getWidth());

    // 等宽：和「导入」一模一样；文字不超盒宽。
    const bool sameWidth = (asrButton.getWidth() == importButton.getWidth());
    const auto mainFont = asrButton.getLookAndFeel().getTextButtonFont (asrButton, asrButton.getHeight());
    const int mainW = juce::GlyphArrangement::getStringWidthInt (mainFont, asrButton.getButtonText());
    const bool textFits = mainW <= asrButton.getWidth() - 4
                          && static_cast<int> (mainFont.getHeight()) <= asrButton.getHeight();
    root->setProperty ("sameWidthAsImport", sameWidth ? 1 : 0);
    root->setProperty ("mainTextW", mainW);
    root->setProperty ("textFits", textFits ? 1 : 0);

    // 右键菜单已去掉：仅以 onMenu 未挂接为证（不再合成右键事件——菜单取消时点进
    // ModalComponentManager 的收尾在无菜单场景下会卡住退出，得不偿失）。
    const bool noRightMenu = (asrButton.onMenu == nullptr);
    root->setProperty ("tierMenuOpened", noRightMenu ? 0 : 1);

    const bool ok = ! labelVisible && ! parented && textIsAsr && hitButton
                    && noRightMenu && sameWidth && textFits;
    root->setProperty ("gate", ok ? "pass" : "fail");
    finish();
}

//==============================================================================
// 自检：整段播放的分段套效果。
// 布置 2 个区间：A=[2,4)s 电平 -6 dB、C=[6,8)s 硬右，中间与两端保持干声；
// 离线按声卡块长把整段走一遍 SelectedRangeSource，按窗口量「处理后 / 原始」的 RMS 比：
// A 应 ≈0.5012、B（区间外）应 ≈1.0、C 左应≈0 / 右应≈1.0。
void MainComponent::runTimelineCheck (const juce::File& wav, const juce::String& pluginKw,
                                      const juce::File& outFile)
{
    juce::String report;
    auto quitSoon = [] { juce::MessageManager::callAsync ([] {
        if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit(); }); };
    const juce::File targetOut = outFile.getFullPathName().isNotEmpty()
                                     ? outFile
                                     : wav.getSiblingFile ("timeline_check.json");
    auto finish = [&] { targetOut.replaceWithText (report); quitSoon(); };

    std::unique_ptr<juce::AudioFormatReader> reader (wav.existsAsFile() ? formatManager.createReaderFor (wav) : nullptr);
    if (reader == nullptr) { report << "error=no reader for " << wav.getFullPathName() << "\n"; finish(); return; }

    const double rate = reader->sampleRate;
    const int srcCh = juce::jmax (1, (int) reader->numChannels);
    juce::AudioBuffer<float> buf (srcCh, (int) reader->lengthInSamples);
    reader->read (&buf, 0, buf.getNumSamples(), 0, true, true);

    const int total = buf.getNumSamples();

    SelectedRangeSource src (buf, 0, total, rate, std::vector<juce::AudioProcessor*>{}, 512, 0.0f, 0.0f);

    auto mkLayer = [&] (double a, double b, float db, float pan,
                        double coreA = -1.0, double coreB = -1.0)
    {
        SelectedRangeSource::MomentLayer L;
        L.startSample = juce::jlimit (0, total, (int) (a * rate));
        L.endSample   = juce::jlimit (0, total, (int) (b * rate));
        L.coreStartSample = juce::jlimit (L.startSample, L.endSample,
                                          (int) ((coreA < 0.0 ? a : coreA) * rate));
        L.coreEndSample   = juce::jlimit (L.startSample, L.endSample,
                                          (int) ((coreB < 0.0 ? b : coreB) * rate));
        L.gainDb = db;
        L.pan    = pan;
        L.hasGainPan = (db != 0.0f) || (pan != 0.0f);
        return L;
    };

    std::vector<SelectedRangeSource::MomentLayer> layers;
    layers.push_back (mkLayer (2.0, 4.0, -6.0f, 0.0f));   // A：电平
    layers.push_back (mkLayer (6.0, 8.0,  0.0f, 1.0f));   // C：硬右

    // 可选：在 D=[10,12)s 挂一个真实 VST3，验证区间里的插件确实在处理波形
    std::vector<std::unique_ptr<juce::AudioPluginInstance>> owned;
    bool pluginLayer = false;
    juce::String pluginName;
    if (pluginKw.isNotEmpty())
    {
        for (const auto& d : knownPluginList.getTypes())
            if (d.name.containsIgnoreCase (pluginKw))
            {
                juce::String err;
                auto inst = pluginFormatManager.createPluginInstance (d, rate, 512, err);
                if (inst != nullptr)
                {
                    inst->setPlayConfigDetails (2, 2, rate, 512);
                    inst->prepareToPlay (rate, 512);

                    // 与真实整段播放同构：层区间 = 核心 ± 前导/尾巴（0.05 / 1.5s）
                    auto L = mkLayer (9.95, 13.5, 0.0f, 0.0f, 10.0, 12.0);
                    L.instances.push_back (inst.get());
                    layers.push_back (std::move (L));
                    owned.push_back (std::move (inst));
                    pluginLayer = true;
                    pluginName  = d.name;
                }
                break;
            }
    }

    src.setMomentLayers (std::move (layers), std::move (owned));
    src.prepareToPlay (512, rate);

    juce::AudioBuffer<float> out (2, total);
    out.clear();
    juce::AudioBuffer<float> blk (2, 512);
    int pos = 0;
    while (pos < total)
    {
        const int n = juce::jmin (512, total - pos);
        blk.clear (0, n);
        juce::AudioSourceChannelInfo info (&blk, 0, n);
        src.getNextAudioBlock (info);
        for (int ch = 0; ch < 2; ++ch) out.copyFrom (ch, pos, blk, ch, 0, n);
        pos += n;
    }

    auto winRms = [] (const juce::AudioBuffer<float>& b, int ch, int a, int e)
    {
        a = juce::jlimit (0, b.getNumSamples(), a);
        e = juce::jlimit (0, b.getNumSamples(), e);
        if (e <= a || ch >= b.getNumChannels()) return 0.0;
        double s = 0.0;
        const float* d = b.getReadPointer (ch);
        for (int i = a; i < e; ++i) s += (double) d[i] * d[i];
        return std::sqrt (s / (double) (e - a));
    };

    auto ratio = [&] (int outCh, double a, double b)
    {
        const int i0 = (int) (a * rate), i1 = (int) (b * rate);
        const double dry = winRms (buf, juce::jmin (outCh, srcCh - 1), i0, i1);
        const double wet = winRms (out, outCh, i0, i1);
        return dry > 1.0e-9 ? wet / dry : 0.0;
    };

    // 窗口都取在区间内部，避开边界块
    const double dryL = ratio (0, 0.5, 1.5), dryR = ratio (1, 0.5, 1.5);
    const double aL   = ratio (0, 2.2, 3.8), aR   = ratio (1, 2.2, 3.8);
    const double bL   = ratio (0, 4.5, 5.5), bR   = ratio (1, 4.5, 5.5);
    const double cL   = ratio (0, 6.2, 7.8), cR   = ratio (1, 6.2, 7.8);

    auto near1 = [] (double v) { return std::abs (v - 1.0) < 0.01; };
    auto near6 = [] (double v) { return std::abs (v - 0.5012) < 0.015; };

    const bool dryOk = near1 (dryL) && near1 (dryR);
    const bool aOk   = near6 (aL) && near6 (aR);
    const bool bOk   = near1 (bL) && near1 (bR);
    const bool cOk   = cL < 0.01 && near1 (cR);

    // 插件区间：处理后的波形应与干声有可见差异（说明插件真的在被调用）
    double maxDiff = 0.0;
    if (pluginLayer)
    {
        const int i0 = (int) (10.2 * rate);
        const int i1 = juce::jmin (total, (int) (11.8 * rate));
        for (int i = i0; i < i1; ++i)
            maxDiff = juce::jmax (maxDiff, (double) std::abs (out.getReadPointer (0)[i]
                                                              - buf.getReadPointer (0)[i]));
    }
    const bool pluginOk = (! pluginLayer) || maxDiff > 1.0e-4;

    // 泄漏校核：修复的是「效果盖到后一段台词」——旧实现尾巴拿后续干声继续过链并
    // 整体替换，后续台词被整段重新处理；新实现尾巴链只喂静音，输出只有本段余响。
    //  - 前导：输出必须保持干声（任何插件在此之前都没收到过信号）→ 严格阈值；
    //  - 尾巴：不能要求 ≡ 干声（混响余响本就该保留），但余响按 RT60 衰减，
    //    到尾巴末端（段尾 +1.35~1.49s）必须已衰到接近零；旧实现这里等于整段
    //    处理过的后续台词（RMS 0.1 量级）→ 用「末端窗口 RMS」区分新旧行为。
    auto diffRms = [&] (double a, double b)
    {
        const int i0 = juce::jlimit (0, total, (int) (a * rate));
        const int i1 = juce::jlimit (0, total, (int) (b * rate));
        if (i1 <= i0) return 0.0;
        double s = 0.0;
        const int dch = juce::jmin (0, srcCh - 1);
        for (int i = i0; i < i1; ++i)
        {
            const double d = (double) out.getReadPointer (0)[i] - buf.getReadPointer (dch)[i];
            s += d * d;
        }
        return std::sqrt (s / (double) (i1 - i0));
    };
    const double leadDiff = pluginLayer ? diffRms (9.6, 10.0)       : 0.0;
    const double tailDecay = pluginLayer ? diffRms (12.05, 12.55)   : 0.0;  // 余响期（仅记录）
    const double tailDiff  = pluginLayer ? diffRms (13.35, 13.49)   : 0.0;  // 末端：必须已衰减
    const bool leakOk = (! pluginLayer) || (leadDiff < 0.01 && tailDiff < 0.05);

    report << "wav=" << wav.getFileName() << "\n"
           << "sampleRate=" << juce::String (rate, 0) << "\n"
           << "srcCh=" << srcCh << "\n"
           << "totalSec=" << juce::String (total / rate, 3) << "\n"
           << "dryL=" << juce::String (dryL, 6) << " dryR=" << juce::String (dryR, 6) << "\n"
           << "segAL=" << juce::String (aL, 6) << " segAR=" << juce::String (aR, 6) << "\n"
           << "segBL=" << juce::String (bL, 6) << " segBR=" << juce::String (bR, 6) << "\n"
           << "segCL=" << juce::String (cL, 6) << " segCR=" << juce::String (cR, 6) << "\n"
           << "dry=" << (dryOk ? "ok" : "FAIL") << "\n"
           << "segA(minus6)=" << (aOk ? "ok" : "FAIL") << "\n"
           << "segB(dry)=" << (bOk ? "ok" : "FAIL") << "\n"
           << "segC(hardRight)=" << (cOk ? "ok" : "FAIL") << "\n"
           << "plugin=" << (pluginLayer ? pluginName : juce::String ("(none)")) << "\n"
           << "pluginMaxDiff=" << juce::String (maxDiff, 6) << "\n"
           << "pluginProcess=" << (pluginOk ? "ok" : "FAIL") << "\n"
           << "leadDiff=" << juce::String (leadDiff, 6) << "\n"
           << "tailDecay=" << juce::String (tailDecay, 6) << "\n"
           << "tailDiff=" << juce::String (tailDiff, 6) << "\n"
           << "leak=" << (leakOk ? "ok" : "FAIL") << "\n"
           << "gate=" << ((dryOk && aOk && bOk && cOk && pluginOk && leakOk) ? "pass" : "fail") << "\n";

    finish();
}

//==============================================================================
// 自检：给 A 段挂一个真实 VST3 并改参数 → 应用 → 切到 B 段（空链）→ 切回 A，
// 检查插件与参数是否被正确回载。结果写 JSON。
void MainComponent::runChainRestoreSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([] {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit(); });
    };

    if (words.size() < 20)
    {
        root->setProperty ("error", "词表不足（需要 ≥20 词）");
        finish();
        return;
    }

    const auto types = knownPluginList.getTypes();
    root->setProperty ("knownTypes", types.size());

    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;

    // 找一个本机能实例化、且参数确实能通过状态保存/恢复的插件。
    // （有些桥接类插件 getStateInformation 不含参数，不适合用来验证回载）
    std::unique_ptr<juce::AudioPluginInstance> probe;
    juce::PluginDescription chosen;
    juce::String firstError, pname;
    double pval = -1.0;
    int tried = 0;
    for (const auto& d : types)
    {
        if (++tried > 40) break;

        juce::String err;
        auto inst = pluginFormatManager.createPluginInstance (d, rate, 512, err);
        if (inst == nullptr)
        {
            if (firstError.isEmpty()) firstError = d.name + " — " + err;
            continue;
        }

        inst->enableAllBuses();
        inst->setPlayConfigDetails (2, 2, rate, 512);
        inst->prepareToPlay (rate, 512);

        // 挑一个普通连续参数（避开 bypass / power / MIDI 映射这类不靠状态保存的）
        juce::AudioProcessorParameter* pp = nullptr;
        for (auto* q : inst->getParameters())
        {
            if (q == nullptr) continue;
            const auto n = q->getName (64);
            if (n.length() < 2) continue;
            if (n.containsIgnoreCase ("bypass") || n.containsIgnoreCase ("power")
                || n.containsIgnoreCase ("midi")) continue;
            pp = q;
            break;
        }
        if (pp == nullptr) continue;

        pp->setValueNotifyingHost (0.25f);
        const double v = (double) pp->getValue();

        juce::MemoryBlock st;
        inst->getStateInformation (st);
        if (st.getSize() < 16) continue;               // 状态里根本没东西

        chosen = d;
        probe  = std::move (inst);
        pname  = pp->getName (64);
        pval   = v;
        break;
    }

    if (probe == nullptr)
    {
        root->setProperty ("error", "没有可加载的插件：" + firstError);
        finish();
        return;
    }

    root->setProperty ("plugin", chosen.name);
    root->setProperty ("paramName", pname);
    root->setProperty ("paramBefore", pval);

    // 挂到槽 0
    stopPlayback();
    {
        auto& slot = current.slots[0];
        releaseSlot (slot, true);
        slot.instance   = std::move (probe);
        slot.name       = chosen.name;
        slot.identifier = chosen.createIdentifierString();
        slot.instance->setPlayConfigDetails (2, 2, rate, 512);
        slot.instance->prepareToPlay (rate, 512);
        updateSlotButtonText (0);
    }

    // A 段：词 0..3 → 应用
    selFirst = 0; selLast = 3;
    applyMoment();

    int recStateSize = 0;
    for (const auto& m : moments)
        if (m.firstWord == 0 && m.lastWord == 3)
        { recStateSize = (int) m.slots[0].state.getSize(); break; }
    root->setProperty ("recordStateSize", recStateSize);

    // B 段：词 10..13 → 清空机架后应用（空链记录）
    selFirst = 10; selLast = 13;
    removeMoment();
    applyMoment();
    root->setProperty ("slot0ClearedOnB", current.slots[0].identifier.isEmpty());

    // 切回 A 段：应把插件与参数一起回载
    selFirst = 0; selLast = 3;
    selectionToMoment();

    const bool loaded = (current.slots[0].instance != nullptr);
    root->setProperty ("slot0Loaded", loaded);
    root->setProperty ("slot0Name", current.slots[0].name);
    root->setProperty ("slot0StateSize", (int) current.slots[0].state.getSize());

    double after = -1.0;
    if (loaded && pname.isNotEmpty())
        for (auto* q : current.slots[0].instance->getParameters())
            if (q != nullptr && q->getName (64) == pname) { after = (double) q->getValue(); break; }

    root->setProperty ("paramAfter", after);

    // 判据：插件被重新加载、且灌进去的状态与记录等长（参数能否读回取决于插件本身，
    // 有些桥接类插件根本不把参数放进状态，所以只作为参考信息输出）
    const bool samePlugin = loaded && current.slots[0].name == chosen.name;
    const bool sameState  = (int) current.slots[0].state.getSize() == recStateSize && recStateSize > 0;
    const bool restored   = samePlugin && sameState;

    root->setProperty ("samePlugin", samePlugin);
    root->setProperty ("sameState", sameState);
    root->setProperty ("paramRestored", std::abs (after - pval) < 0.02);
    root->setProperty ("restored", restored);
    root->setProperty ("gate", restored ? "pass" : "fail");

    finish();
}

//==============================================================================
// 自检：模拟用户的真实动作——A 段应用插件 → B 段换另一个插件 → 单击回到 A，
// 验证「单击只放光标」这条路径也能把插件名、参数状态与电平/声像显示回来。
void MainComponent::runInstanceReuseSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([] {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit(); });
    };

    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
    juce::String err;
    juce::PluginDescription desc;
    for (const auto& d : knownPluginList.getTypes())
    {
        if (! d.name.containsIgnoreCase ("API-2500")) continue;
        desc = d;
        break;
    }
    if (desc.name.isEmpty())
    {
        root->setProperty ("error", juce::String::fromUTF8 ("找不到 API-2500 测试插件"));
        finish();
        return;
    }

    auto inst = pluginFormatManager.createPluginInstance (desc, rate, 512, err);
    if (inst == nullptr)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("实例创建失败"));
        finish();
        return;
    }

    juce::AudioPluginInstance* addr0 = inst.get();
    auto& slot = current.slots[0];
    slot.instance   = std::move (inst);
    slot.name       = desc.name;
    slot.identifier = desc.createIdentifierString();
    updateSlotButtonText (0);

    // 手动清槽：实例应进退休池，池中能按 identifier 找回同一地址
    clearSlot (0);
    const bool inPool = ! retiredInstances.empty();
    // clearSlot 已把 slot.identifier 清空，所以这里直接用 desc id 取
    auto reused = takeRetiredInstance (desc.createIdentifierString());
    juce::AudioPluginInstance* addr1 = reused != nullptr ? reused.get() : nullptr;
    const bool sameAddress = (addr1 == addr0);

    // 放回 slot，模拟"点回旧段"再次装载，确认仍是同一实例
    slot.instance   = std::move (reused);
    slot.name       = desc.name;
    slot.identifier = desc.createIdentifierString();
    slot.instance->setPlayConfigDetails (2, 2, rate, 512);
    slot.instance->prepareToPlay (rate, 512);
    updateSlotButtonText (0);

    const bool ok = inPool && sameAddress && slot.instance != nullptr;
    root->setProperty ("inPool", inPool ? 1 : 0);
    root->setProperty ("sameAddress", sameAddress ? 1 : 0);
    root->setProperty ("slotReloaded", slot.instance != nullptr ? 1 : 0);
    root->setProperty ("retiredLeft", (int) retiredInstances.size());
    root->setProperty ("gate", ok ? "pass" : "fail");
    finish();
}

void MainComponent::runClickRestoreSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([] {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit(); });
    };

    if (words.size() < 24)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("词表不足（需要 ≥24 词）"));
        finish();
        return;
    }

    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
    const int devBlock = getDeviceBlockSize();

    struct Pick
    {
        juce::PluginDescription desc;
        std::unique_ptr<juce::AudioPluginInstance> inst;
        juce::String paramName;
        double paramValue = -1.0;
        juce::MemoryBlock state;
    };

    auto pickPlugin = [&] (const juce::String& skipId, const juce::String& keyword) -> Pick
    {
        Pick r;
        for (const auto& d : knownPluginList.getTypes())
        {
            if (keyword.isNotEmpty() && ! d.name.containsIgnoreCase (keyword)) continue;
            const juce::String id = d.createIdentifierString();
            if (id.isEmpty() || id == skipId) continue;

            juce::String err;
            auto inst = pluginFormatManager.createPluginInstance (d, rate, devBlock, err);
            if (inst == nullptr) continue;

            inst->enableAllBuses();
            inst->setPlayConfigDetails (2, 2, rate, devBlock);
            inst->prepareToPlay (rate, devBlock);

            juce::AudioProcessorParameter* pp = nullptr;
            for (auto* q : inst->getParameters())
            {
                if (q == nullptr) continue;
                const juce::String n = q->getName (64);
                if (n.length() < 2 || n.containsIgnoreCase ("bypass")
                    || n.containsIgnoreCase ("power") || n.containsIgnoreCase ("midi")
                    || n.containsIgnoreCase ("enable") || n.containsIgnoreCase ("preset")) continue;
                pp = q;
                break;
            }
            if (pp == nullptr) continue;

            pp->setValueNotifyingHost (skipId.isEmpty() ? 0.25f : 0.75f);
            juce::MemoryBlock st;
            inst->getStateInformation (st);
            if (st.getSize() < 16) continue;

            r.desc       = d;
            r.inst       = std::move (inst);
            r.paramName  = pp->getName (64);
            r.paramValue = (double) pp->getValue();
            r.state      = st;
            return r;
        }
        return r;
    };

    auto putInSlot0 = [&] (Pick& p)
    {
        auto& slot = current.slots[0];
        releaseSlot (slot, true);
        slot.instance   = std::move (p.inst);
        slot.name       = p.desc.name;
        slot.identifier = p.desc.createIdentifierString();
        slot.instance->setPlayConfigDetails (2, 2, rate, devBlock);
        slot.instance->prepareToPlay (rate, devBlock);
        if (p.state.getSize() > 0)
            slot.instance->setStateInformation (p.state.getData(), (int) p.state.getSize());
        slot.state = p.state;
        // 离散参数在 setStateInformation 之后才落到最终值，期望值要以槽内实例为准
        if (p.paramName.isNotEmpty())
            for (auto* q : slot.instance->getParameters())
                if (q != nullptr && q->getName (64) == p.paramName)
                { p.paramValue = (double) q->getValue(); break; }
        updateSlotButtonText (0);
    };

    auto applyAt = [&] (int first, int last, float gainDb, float pan)
    {
        stopPlayback();
        selFirst = first;
        selLast  = last;
        preciseSelection = false;
        current.gainDb = gainDb;
        current.pan    = pan;
        syncGainPanControls();
        applyMoment();
    };

    auto readParam = [&] (const juce::String& name) -> double
    {
        if (current.slots[0].instance == nullptr) return -1.0;
        for (auto* q : current.slots[0].instance->getParameters())
            if (q != nullptr && q->getName (64) == name) return (double) q->getValue();
        return -1.0;
    };

    Pick a = pickPlugin ({}, {});
    if (a.inst == nullptr)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("找不到可加载的插件 A"));
        finish();
        return;
    }
    juce::String idA = a.desc.createIdentifierString();
    putInSlot0 (a);
    applyAt (0, 3, 4.8f, -0.42f);
    const int stateA = (int) moments.back().slots[0].state.getSize();

    // B 段：清空机架后换第二个插件，避免两段其实是同一个实例
    selFirst = 10; selLast = 13;
    removeMoment();
    Pick b = pickPlugin (idA, {});
    if (b.inst == nullptr)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("找不到可加载的插件 B"));
        finish();
        return;
    }
    juce::String idB = b.desc.createIdentifierString();
    putInSlot0 (b);
    applyAt (10, 13, -2.5f, 0.6f);
    const int stateB = (int) moments.back().slots[0].state.getSize();

    root->setProperty ("pluginA", a.desc.name);
    root->setProperty ("pluginB", b.desc.name);
    root->setProperty ("paramA", a.paramName);
    root->setProperty ("paramAExpected", a.paramValue);
    root->setProperty ("paramB", b.paramName);
    root->setProperty ("paramBExpected", b.paramValue);
    root->setProperty ("stateA", stateA);
    root->setProperty ("stateB", stateB);
    root->setProperty ("moments", (int) moments.size());

    // 关键路径：单击落在已应用段里的词 —— 机架要读回，选区也要读回（0..3），
    // 否则想改这段效果还得重新拖一遍。以前这里清掉选区就直接返回，完全不碰机架。
    setCursorWord (1);
    const bool aPluginOk = current.slots[0].identifier == idA
                        && current.slots[0].instance != nullptr;
    const bool aStateOk  = (int) current.slots[0].state.getSize() == stateA && stateA > 0;
    const double aAfter  = aPluginOk ? readParam (a.paramName) : -1.0;
    const bool aParamOk  = std::abs (aAfter - a.paramValue) < 0.02;
    const bool aGainOk   = std::abs (current.gainDb - 4.8f) < 1.0e-3f
                        && std::abs (current.pan + 0.42f) < 1.0e-3f;
    const bool aSelRestored = selFirst == 0 && selLast == 3;

    root->setProperty ("clickA_slot", current.slots[0].identifier);
    root->setProperty ("clickA_state", (int) current.slots[0].state.getSize());
    root->setProperty ("clickA_param", aAfter);
    root->setProperty ("clickA_gain", current.gainDb);
    root->setProperty ("clickA_pan", current.pan);
    root->setProperty ("clickA_selRestored", aSelRestored ? 1 : 0);

    setCursorWord (11);
    const bool bPluginOk = current.slots[0].identifier == idB
                        && current.slots[0].instance != nullptr;
    const bool bStateOk  = (int) current.slots[0].state.getSize() == stateB && stateB > 0;
    const double bAfter  = bPluginOk ? readParam (b.paramName) : -1.0;
    const bool bParamOk  = std::abs (bAfter - b.paramValue) < 0.02;
    const bool bGainOk   = std::abs (current.gainDb + 2.5f) < 1.0e-3f
                        && std::abs (current.pan - 0.6f) < 1.0e-3f;

    root->setProperty ("clickB_slot", current.slots[0].identifier);
    root->setProperty ("clickB_state", (int) current.slots[0].state.getSize());
    root->setProperty ("clickB_param", bAfter);
    root->setProperty ("clickB_gain", current.gainDb);
    root->setProperty ("clickB_pan", current.pan);

    // 点在没有已应用记录的词上：不应崩溃，也不该伪造出选区
    setCursorWord (20);
    root->setProperty ("clickEmpty_selFirst", selFirst);
    root->setProperty ("clickEmpty_caretOnly", (selFirst == -1 && selLast == -1) ? 1 : 0);

    root->setProperty ("aPluginOk", aPluginOk ? 1 : 0);
    root->setProperty ("aStateOk",  aStateOk  ? 1 : 0);
    root->setProperty ("aParamOk",  aParamOk  ? 1 : 0);
    root->setProperty ("aGainOk",   aGainOk   ? 1 : 0);
    root->setProperty ("bPluginOk", bPluginOk ? 1 : 0);
    root->setProperty ("bStateOk",  bStateOk  ? 1 : 0);
    root->setProperty ("bParamOk",  bParamOk  ? 1 : 0);
    root->setProperty ("bGainOk",   bGainOk   ? 1 : 0);

    const bool gate = aPluginOk && aStateOk && aParamOk && aGainOk && aSelRestored
                   && bPluginOk && bStateOk && bParamOk && bGainOk
                   && selFirst == -1;
    root->setProperty ("gate", gate ? "pass" : "fail");
    finish();
}

//==============================================================================
// --test-remove 自检：验证「移除」按钮在无选区（只有光标）时也能删掉光标所在段。
// 背景：以前 removeMoment() 要求 selFirst>=0 才动手，而单击词只放光标，
// 于是用户点回已应用段再按「移除」毫无反应。
// 现在点回已应用段会把选区读回来，所以这里额外手动清一次选区，保证 caret 路径不脱测。
// 需配 --test-load + --test-words 载入词表。
void MainComponent::runRemoveSelfTest (const juce::File& outFile)
{
    juce::DynamicObject::Ptr root = new juce::DynamicObject ();
    juce::var report (root);
    auto finish = [&]
    {
        outFile.replaceWithText (juce::JSON::toString (report, true));
        juce::MessageManager::callAsync ([] {
            if (auto* app = juce::JUCEApplication::getInstance()) app->systemRequestedQuit(); });
    };

    if (words.size() < 24)
    {
        root->setProperty ("error", juce::String::fromUTF8 ("词表不足（需要 ≥24 词）"));
        finish();
        return;
    }

    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
    int devBlock = 512;
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        devBlock = juce::jmax (32, dev->getCurrentBufferSizeSamples());

    // 找任意一个能加载的插件，放进槽位 0
    juce::PluginDescription desc;
    juce::String err;
    for (const auto& d : knownPluginList.getTypes())
    {
        auto probe = pluginFormatManager.createPluginInstance (d, rate, devBlock, err);
        if (probe != nullptr) { desc = d; break; }
    }
    if (desc.name.isEmpty())
    {
        root->setProperty ("error", juce::String::fromUTF8 ("找不到可加载的插件"));
        finish();
        return;
    }

    auto& slot0 = current.slots[0];
    releaseSlot (slot0, true);
    slot0.instance   = pluginFormatManager.createPluginInstance (desc, rate, devBlock, err);
    slot0.name       = desc.name;
    slot0.identifier = desc.createIdentifierString();
    if (slot0.instance != nullptr)
    {
        slot0.instance->enableAllBuses();
        slot0.instance->setPlayConfigDetails (2, 2, rate, devBlock);
        slot0.instance->prepareToPlay (rate, devBlock);
    }
    updateSlotButtonText (0);

    // 应用两段：A=0..3，B=10..13（同用槽位 0 的插件，靠词段区分记录）
    auto applyAt = [&] (int first, int last)
    {
        stopPlayback();
        selFirst = first;
        selLast  = last;
        preciseSelection = false;
        current.gainDb = 3.0f;
        current.pan    = 0.25f;
        syncGainPanControls();
        applyMoment();
    };

    applyAt (0, 3);
    applyAt (10, 13);
    const int before = (int) moments.size();   // 期望 2

    // 关键路径：单击 A 段内的词 1 —— 光标落下，同时把 A 段选区（0..3）读回来
    setCursorWord (1);
    const bool selRestoredBefore = (selFirst == 0 && selLast == 3 && caretWord == 1);
    const bool reloadedBefore  = slot0.identifier == desc.createIdentifierString()
                              && slot0.instance != nullptr;

    // 「无选区 + 光标」这条原始路径继续测：手动清掉刚读回的选区，
    // 模拟旧版单击只放光标的现场（这条路径以前会毫无反应）。
    selFirst = selLast = -1;
    removeMoment();

    const int afterRemove = (int) moments.size();          // 期望 1
    const bool aDeleted   = ! moments.empty()
                          && moments.back().firstWord == 10 && moments.back().lastWord == 13;
    const bool bKept      = moments.size() == 1
                          && moments[0].firstWord == 10 && moments[0].lastWord == 13;
    const bool slotCleared = slot0.instance == nullptr && slot0.identifier.isEmpty();
    const bool caretKept    = caretWord == 1;
    const bool selCleared   = selFirst == -1 && selLast == -1;
    const bool appliedFlag  = ! current.applied;

    root->setProperty ("plugin", desc.name);
    root->setProperty ("momentsBefore", before);
    root->setProperty ("momentsAfter", afterRemove);
    root->setProperty ("selRestoredBefore", selRestoredBefore ? 1 : 0);
    root->setProperty ("reloadedBefore", reloadedBefore ? 1 : 0);
    root->setProperty ("aDeleted", aDeleted ? 1 : 0);
    root->setProperty ("bKept", bKept ? 1 : 0);
    root->setProperty ("slotCleared", slotCleared ? 1 : 0);
    root->setProperty ("caretKept", caretKept ? 1 : 0);
    root->setProperty ("selCleared", selCleared ? 1 : 0);
    root->setProperty ("appliedFlag", appliedFlag ? 1 : 0);

    // 反向路径：光标落在没有已应用记录的词上，移除不应误删 B 段
    setCursorWord (20);
    const int beforeNoop = (int) moments.size();
    removeMoment();
    const int afterNoop = (int) moments.size();
    const bool noOpOk = beforeNoop == afterNoop && beforeNoop == 1;

    root->setProperty ("noopBefore", beforeNoop);
    root->setProperty ("noopAfter", afterNoop);
    root->setProperty ("noopOk", noOpOk ? 1 : 0);

    // 新路径：机架里装着插件、电平声像偏离零位，但光标落在「没有已应用记录」
    // 的词上——移除仍要起作用：清空插槽并把电平/声像归零，但不删任何记录。
    releaseSlot (slot0, true);
    slot0.instance   = pluginFormatManager.createPluginInstance (desc, rate, devBlock, err);
    slot0.name       = desc.name;
    slot0.identifier = desc.createIdentifierString();
    if (slot0.instance != nullptr)
    {
        slot0.instance->enableAllBuses();
        slot0.instance->setPlayConfigDetails (2, 2, rate, devBlock);
        slot0.instance->prepareToPlay (rate, devBlock);
    }
    current.gainDb = 4.5f;
    current.pan    = -0.4f;
    syncGainPanControls();
    setCursorWord (20);
    const bool stillNoRecord = findAppliedMomentFor (20, 20) < 0;
    const int beforeClearRack = (int) moments.size();

    removeMoment();

    const bool rackClearedNow  = slot0.instance == nullptr && slot0.identifier.isEmpty();
    const bool gainPanZeroed   = std::abs (current.gainDb) < 1.0e-6f && std::abs (current.pan) < 1.0e-6f;
    const bool recordUntouched = (int) moments.size() == beforeClearRack && beforeClearRack == 1;

    root->setProperty ("stillNoRecord", stillNoRecord ? 1 : 0);
    root->setProperty ("rackClearedNow", rackClearedNow ? 1 : 0);
    root->setProperty ("gainPanZeroed", gainPanZeroed ? 1 : 0);
    root->setProperty ("recordUntouched", recordUntouched ? 1 : 0);

    // 机架已空、光标仍无记录：此时移除应回到「无需移除」的静默路径
    const bool emptyRackBefore = slot0.instance == nullptr && slot0.identifier.isEmpty();
    removeMoment();
    const bool emptyRackNoopOk = emptyRackBefore && (int) moments.size() == 1;

    root->setProperty ("emptyRackNoopOk", emptyRackNoopOk ? 1 : 0);

    const bool gate = selRestoredBefore && reloadedBefore && aDeleted && bKept
                   && slotCleared && caretKept && selCleared && appliedFlag && noOpOk
                   && stillNoRecord && rackClearedNow && gainPanZeroed && recordUntouched
                   && emptyRackNoopOk;
    root->setProperty ("gate", gate ? "pass" : "fail");
    finish();
}


#endif // VM_ENABLE_SELFTESTS
