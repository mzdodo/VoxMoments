#include "MainComponent.h"
#include "McpServer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

//==============================================================================
// MCP：完整状态快照（只在消息线程调用——所有字段读的都是界面上的那一份）。
juce::var MainComponent::mcpGetStateJson()
{
    juce::DynamicObject::Ptr root (new juce::DynamicObject());

    juce::DynamicObject::Ptr audio (new juce::DynamicObject());
    if (audioBuffer != nullptr && sampleRate > 0.0)
    {
        audio->setProperty ("loaded", true);
        audio->setProperty ("path", currentAudioFile.getFullPathName());
        audio->setProperty ("sampleRate", sampleRate);
        audio->setProperty ("seconds", (double) audioBuffer->getNumSamples() / sampleRate);
        audio->setProperty ("channels", audioBuffer->getNumChannels());
    }
    else
        audio->setProperty ("loaded", false);
    root->setProperty ("audio", juce::var (audio.get()));

    root->setProperty ("wordCount", (int) words.size());
    root->setProperty ("caretWord", caretWord);

    juce::DynamicObject::Ptr sel (new juce::DynamicObject());
    sel->setProperty ("first", selFirst);
    sel->setProperty ("last", selLast);
    sel->setProperty ("start", selStart);
    sel->setProperty ("end", selEnd);
    sel->setProperty ("precise", preciseSelection);
    root->setProperty ("selection", juce::var (sel.get()));

    juce::Array<juce::var> momArr;
    for (int i = 0; i < (int) moments.size(); ++i)
    {
        const auto& m = moments[(size_t) i];
        juce::DynamicObject::Ptr mo (new juce::DynamicObject());
        mo->setProperty ("index", i);
        mo->setProperty ("firstWord", m.firstWord);
        mo->setProperty ("lastWord", m.lastWord);
        mo->setProperty ("start", m.start);
        mo->setProperty ("end", m.end);
        mo->setProperty ("gainDb", (double) m.gainDb);
        mo->setProperty ("pan", (double) m.pan);
        juce::StringArray chain;
        for (int k = 0; k < 6; ++k)
            if (m.slots[(size_t) k].identifier.isNotEmpty())
                chain.add (m.slots[(size_t) k].name
                           + (m.slots[(size_t) k].bypassed ? juce::String ("(off)") : juce::String()));
        mo->setProperty ("chain", chain.joinIntoString (" > "));
        momArr.add (juce::var (mo.get()));
    }
    root->setProperty ("moments", momArr);

    juce::Array<juce::var> slotArr;
    for (int i = 0; i < 6; ++i)
    {
        const auto& s = current.slots[(size_t) i];
        juce::DynamicObject::Ptr so (new juce::DynamicObject());
        so->setProperty ("slot", i + 1);
        so->setProperty ("plugin", s.name);
        so->setProperty ("loaded", s.instance != nullptr || s.identifier.isNotEmpty());
        so->setProperty ("bypassed", s.bypassed);
        slotArr.add (juce::var (so.get()));
    }
    root->setProperty ("slots", slotArr);

    root->setProperty ("levelDb", (double) current.gainDb);
    root->setProperty ("pan", (double) current.pan);
    root->setProperty ("playing", playing.load());
    root->setProperty ("playheadSec", playheadSec);
    root->setProperty ("loopingMoment", loopingMoment);
    root->setProperty ("searchMatches", getSearchMatchCount());
    root->setProperty ("searchActive", getSearchActiveIndex());
    root->setProperty ("busy", busy.load());
    root->setProperty ("pluginsScanning", pluginsScanning.load());
    root->setProperty ("modal", juce::ModalComponentManager::getInstance()->getNumModalComponents() > 0);

    juce::DynamicObject::Ptr asr (new juce::DynamicObject());
    if (asrState != nullptr && ! asrState->finished.load())
    {
        asr->setProperty ("running", true);
        const double p = asrState->progress.load();
        asr->setProperty ("progress", p < 0.0 ? -1.0 : p * 100.0);   // <0：脚本还没报进度
    }
    else
        asr->setProperty ("running", false);
#ifdef VM_CPU_ONLY
    asr->setProperty ("tier", "cpu");
#else
    asr->setProperty ("tier", asrUseCpu ? "cpu" : "gpu");
#endif
    asr->setProperty ("hotwords", asrHotwords);
    root->setProperty ("asr", juce::var (asr.get()));

    const auto setup = deviceManager.getAudioDeviceSetup();
    juce::DynamicObject::Ptr dev (new juce::DynamicObject());
    dev->setProperty ("type", deviceManager.getCurrentAudioDeviceType());
    dev->setProperty ("name", setup.outputDeviceName);
    dev->setProperty ("sampleRate", setup.sampleRate);
    dev->setProperty ("bufferSize", setup.bufferSize);
    root->setProperty ("device", juce::var (dev.get()));

    root->setProperty ("project", currentProjectFile.getFullPathName());
    root->setProperty ("status", statusLabel.getText());
    return juce::var (root.get());
}

//==============================================================================
// MCP：工具派发。永远在消息线程跑（McpServer 经 executor 投递），所以内部直接
// 调各私有成员函数没有竞态。约定：成功回紧凑 JSON（含 ok:true）；isError=true
// 是 MCP 语义的工具级错误，文本为人读的中文。弹窗（模态）在场时只放行只读与
// 安全工具，改状态一律拒绝——防和文件框/确认框抢状态。
juce::String MainComponent::mcpToolCall (const juce::String& tool, const juce::var& args, bool& isError)
{
    isError = false;
    auto fail = [&isError] (const juce::String& msg) -> juce::String
    {
        isError = true;
        return msg;
    };
    auto okJson = [] (juce::DynamicObject* o) -> juce::String
    {
        o->setProperty ("ok", true);
        return juce::JSON::toString (juce::var (o), true);
    };
    auto strArg = [&args] (const char* name) { return args.getProperty (name, juce::var()).toString().trim(); };
    auto getIntArg = [&args] (const char* name, int& out) -> bool
    {
        if (! args.hasProperty (name)) return false;
        const auto v = args.getProperty (name, juce::var());
        if (! (v.isInt() || v.isInt64())) return false;
        out = (int) v;
        return true;
    };
    auto getNumArg = [&args] (const char* name, double& out) -> bool
    {
        if (! args.hasProperty (name)) return false;
        const auto v = args.getProperty (name, juce::var());
        if (! (v.isInt() || v.isInt64() || v.isDouble())) return false;
        out = (double) v;
        return std::isfinite (out);
    };
    auto getBoolArg = [&args] (const char* name, bool& out) -> bool
    {
        if (! args.hasProperty (name)) return false;
        const auto v = args.getProperty (name, juce::var());
        if (! v.isBool()) return false;
        out = (bool) v;
        return true;
    };

    const bool readOnly = tool == "get_state" || tool == "screenshot" || tool == "list_devices"
                       || tool == "stop" || tool == "asr_cancel" || tool == "quit";
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() > 0 && ! readOnly)
        return fail (juce::String::fromUTF8 ("界面正有模态弹窗（文件框/确认框），拒绝改动状态——先截图看看，把弹窗处理掉再调"));
    if (busy.load() && ! readOnly)
        return fail (juce::String::fromUTF8 ("应用正忙（识别/导出进行中），等 get_state.busy=false 或先 asr_cancel 再调"));

    //---------------------------------------------------------- 状态
    if (tool == "get_state")
        return juce::JSON::toString (mcpGetStateJson(), true);

    if (tool == "screenshot")
    {
        auto* top = getTopLevelComponent();
        if (top == nullptr || top->getWidth() <= 0 || top->getHeight() <= 0)
            return fail (juce::String::fromUTF8 ("窗口还没就绪"));
        // SoftwareImageType：像素确定，不受硬件加速路径影响（截图是要给程序看的）
        const auto img = top->createComponentSnapshot (top->getLocalBounds(), true, 1.0f,
                                                       juce::SoftwareImageType());
        juce::MemoryOutputStream mos;
        juce::PNGImageFormat png;
        if (! png.writeImageToStream (img, mos) || mos.getDataSize() == 0)
            return fail (juce::String::fromUTF8 ("PNG 编码失败"));
        return "data:image/png;base64," + juce::Base64::toBase64 (mos.getData(), mos.getDataSize());
    }

    //---------------------------------------------------------- 素材
    if (tool == "load_audio")
    {
        const auto path = strArg ("path").unquoted();
        const juce::File f (path);
        if (path.isEmpty() || ! f.existsAsFile())
            return fail (juce::String::fromUTF8 ("找不到文件：") + path);
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (! importAudioFile (f) || audioBuffer == nullptr || sampleRate <= 0.0)
            return fail (statusLabel.getText().isNotEmpty()
                             ? statusLabel.getText()
                             : juce::String::fromUTF8 ("导入失败（不支持的格式或文件损坏）"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("path", f.getFullPathName());
        o->setProperty ("sampleRate", sampleRate);
        o->setProperty ("seconds", (double) audioBuffer->getNumSamples() / sampleRate);
        o->setProperty ("note", juce::String::fromUTF8 ("词表已清空：继续 load_words 或 asr"));
        return okJson (o.get());
    }

    if (tool == "load_words")
    {
        const auto path = strArg ("path").unquoted();
        const juce::File f (path);
        if (path.isEmpty() || ! f.existsAsFile())
            return fail (juce::String::fromUTF8 ("找不到词表文件：") + path);
        if (! loadWordsFromJson (f) || words.empty())
            return fail (juce::String::fromUTF8 ("词表加载失败或为空（检查 JSON 格式：{\"words\":[{word,start,end}]}），见状态栏"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("wordCount", (int) words.size());
        return okJson (o.get());
    }

    if (tool == "asr")
    {
        if (pluginsScanning.load())
            return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再识别"));
        const auto wav = strArg ("wav").unquoted();
        if (wav.isNotEmpty())
        {
            const juce::File f (wav);
            if (! f.existsAsFile())
                return fail (juce::String::fromUTF8 ("找不到音频文件：") + wav);
            if (! importAudioFile (f) || audioBuffer == nullptr || sampleRate <= 0.0)
                return fail (statusLabel.getText().isNotEmpty()
                                 ? statusLabel.getText()
                                 : juce::String::fromUTF8 ("导入失败（不支持的格式或文件损坏）"));
        }
        if (currentAudioFile == juce::File())
            return fail (juce::String::fromUTF8 ("还没有音频：先 load_audio 或带 wav 参数调用"));

        bool cpu = asrUseCpu;
#ifndef VM_CPU_ONLY
        // GPU 档硬件不够就直接说清楚——等价于界面上的「显存不足」弹窗，但走 isError 不弹窗
        if (! cpu && ! gpuMeetsAsrRequirements (probeAsrHardware()))
            return fail (juce::String::fromUTF8 ("GPU 档需约 6GB 显存，当前机器不够；先 set_tier cpu 再识别"));
#endif
        const auto hot = strArg ("hotwords");
        runASRWith (cpu, hot.isEmpty() ? asrHotwords : hot);
        if (! busy.load())
            return fail (statusLabel.getText().isNotEmpty()
                             ? statusLabel.getText()
                             : juce::String::fromUTF8 ("未能启动识别脚本"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("started", true);
        o->setProperty ("tier", cpu ? "cpu" : "gpu");
        o->setProperty ("hint", juce::String::fromUTF8 ("轮询 get_state 到 busy=false；成功词表自动装载，失败看 status"));
        return okJson (o.get());
    }

    if (tool == "asr_cancel")
    {
        if (asrState == nullptr || asrState->finished.load())
            return fail (juce::String::fromUTF8 ("没有正在跑的识别/对齐任务"));
        requestTaskCancel (asrState);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("cancelling", true);
        return okJson (o.get());
    }

    //---------------------------------------------------------- 选区
    if (tool == "select")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (words.empty()) return fail (juce::String::fromUTF8 ("还没有词表：先 load_words 或 asr"));
        int first = 0, last = 0;
        if (! getIntArg ("first", first)) return fail (juce::String::fromUTF8 ("first 必须为整数"));
        if (args.hasProperty ("last"))
        {
            if (! getIntArg ("last", last)) return fail (juce::String::fromUTF8 ("last 必须为整数"));
        }
        else
            last = first;
        if (first < 0 || last < 0 || first >= (int) words.size() || last >= (int) words.size())
            return fail (juce::String::fromUTF8 ("词下标越界，有效范围 0..") + juce::String ((int) words.size() - 1));
        selectWordRange (first, last);
        commitWordSelection();   // 回载该段已记录的电平/声像与插件链（和界面松手等价）
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("first", juce::jmin (first, last));
        o->setProperty ("last",  juce::jmax (first, last));
        o->setProperty ("selStart", selStart);
        o->setProperty ("selEnd", selEnd);
        return okJson (o.get());
    }

    if (tool == "set_caret")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (words.empty()) return fail (juce::String::fromUTF8 ("还没有词表"));
        int idx = 0;
        if (! getIntArg ("index", idx)) return fail (juce::String::fromUTF8 ("index 必须为整数"));
        if (idx < 0 || idx >= (int) words.size())
            return fail (juce::String::fromUTF8 ("词下标越界，有效范围 0..") + juce::String ((int) words.size() - 1));
        setCursorWord (idx);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("caretWord", caretWord);
        return okJson (o.get());
    }

    if (tool == "set_selection_time")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (words.empty()) return fail (juce::String::fromUTF8 ("还没有词表"));
        double a = 0.0, b = 0.0;
        if (! getNumArg ("start", a) || ! getNumArg ("end", b))
            return fail (juce::String::fromUTF8 ("start/end 必须为有效数字（秒）"));
        if (a > b) std::swap (a, b);
        if (a < 0.0) a = 0.0;
        if (b <= a) return fail (juce::String::fromUTF8 ("时间区间无效（end 必须大于 start）"));
        const double dur = (audioBuffer != nullptr && sampleRate > 0.0)
                             ? (double) audioBuffer->getNumSamples() / sampleRate : 0.0;
        if (dur > 0.0)
        {
            if (a >= dur) return fail (juce::String::fromUTF8 ("起点超出音频时长 ") + juce::String (dur, 2) + "s");
            b = juce::jmin (b, dur);
        }
        // 与拖波形把手完全同一条路：preciseSelection + 按时间反推词区间 + 回载该段参数
        selStart = a;
        selEnd   = b;
        updateWordRangeFromTime();
        repaint();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("start", selStart);
        o->setProperty ("end", selEnd);
        o->setProperty ("firstWord", selFirst);
        o->setProperty ("lastWord", selLast);
        return okJson (o.get());
    }

    if (tool == "search")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (words.empty()) return fail (juce::String::fromUTF8 ("还没有词表"));
        const auto q = strArg ("text");
        searchBox.setText (q, juce::dontSendNotification);
        applySearch (true);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("matches", getSearchMatchCount());
        o->setProperty ("active", getSearchActiveIndex());
        return okJson (o.get());
    }

    if (tool == "search_step")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (words.empty()) return fail (juce::String::fromUTF8 ("还没有词表"));
        int dirVal = 1;
        if (args.hasProperty ("dir") && ! getIntArg ("dir", dirVal))
            return fail (juce::String::fromUTF8 ("dir 必须为整数（1 或 -1）"));
        const int dir = dirVal < 0 ? -1 : 1;
        stepSearchMatch (dir);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("matches", getSearchMatchCount());
        o->setProperty ("active", getSearchActiveIndex());
        return okJson (o.get());
    }

    //---------------------------------------------------------- 效果
    if (tool == "apply_moment")
    {
        if (selFirst < 0) return fail (juce::String::fromUTF8 ("没有选区：先 select 或 set_selection_time"));
        applyMoment();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("momentCount", (int) moments.size());
        return okJson (o.get());
    }

    if (tool == "remove_moment")
    {
        const int before = (int) moments.size();
        removeMoment();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("removedRecord", (int) moments.size() < before);
        o->setProperty ("momentCount", (int) moments.size());
        return okJson (o.get());
    }

    if (tool == "reset")
    {
        resetSection();   // 直接执行（界面上的确认弹窗只属于人手路径）
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        return okJson (o.get());
    }

    if (tool == "set_level")
    {
        double dbVal = 0.0;
        if (! getNumArg ("db", dbVal)) return fail (juce::String::fromUTF8 ("db 必须为有效数字"));
        const double db = juce::jlimit (-24.0, 12.0, dbVal);
        levelSlider.setValue (db, juce::sendNotificationSync);   // 走 gainPanChanged：写回对应已应用记录 + 推进试听源
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("levelDb", (double) current.gainDb);
        return okJson (o.get());
    }

    if (tool == "set_pan")
    {
        double panVal = 0.0;
        if (! getNumArg ("pan", panVal)) return fail (juce::String::fromUTF8 ("pan 必须为有效数字"));
        const double pan = juce::jlimit (-1.0, 1.0, panVal);
        panSlider.setValue (pan, juce::sendNotificationSync);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("pan", (double) current.pan);
        return okJson (o.get());
    }

    //---------------------------------------------------------- 插件
    if (tool == "load_plugin")
    {
        int slot = 0;
        if (! getIntArg ("slot", slot) || ! args.hasProperty ("name"))
            return fail (juce::String::fromUTF8 ("slot 须为 1..6 整数且必须给出 name"));
        juce::String err;
        if (! loadPluginByName (slot - 1, strArg ("name"), err))
            return fail (err);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("slot", slot);
        o->setProperty ("plugin", current.slots[(size_t) slot - 1].name);
        return okJson (o.get());
    }

    if (tool == "clear_slot")
    {
        int slot = 0;
        if (! getIntArg ("slot", slot) || slot < 1 || slot > 6)
            return fail (juce::String::fromUTF8 ("slot 须为 1..6 整数"));
        clearSlot (slot - 1);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("slot", slot);
        return okJson (o.get());
    }

    if (tool == "set_bypass")
    {
        int slot = 0;
        bool on = false;
        if (! getIntArg ("slot", slot) || ! getBoolArg ("on", on))
            return fail (juce::String::fromUTF8 ("slot 须为 1..6 整数且 on 须为布尔值"));
        if (slot < 1 || slot > 6) return fail (juce::String::fromUTF8 ("槽位须为 1..6"));
        auto& s = current.slots[(size_t) slot - 1];
        if (s.instance == nullptr)
            return fail (juce::String::fromUTF8 ("槽 ") + juce::String (slot) + juce::String::fromUTF8 (" 没有插件，谈不上禁用"));
        if (s.bypassed != on)
            toggleSlotBypass (slot - 1);   // 复用界面开关：写回记录 + 停播旧链
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("slot", slot);
        o->setProperty ("bypassed", s.bypassed);
        return okJson (o.get());
    }

    if (tool == "scan_plugins")
    {
        if (pluginsScanning.load())
        {
            juce::DynamicObject::Ptr o (new juce::DynamicObject());
            o->setProperty ("started", false);
            o->setProperty ("note", juce::String::fromUTF8 ("扫描已在进行，轮询 get_state.pluginsScanning=false"));
            return okJson (o.get());
        }
        bool full = false;
        if (args.hasProperty ("full") && ! getBoolArg ("full", full))
            return fail (juce::String::fromUTF8 ("full 必须为布尔值"));
        scanPlugins (full);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("started", true);
        o->setProperty ("note", juce::String::fromUTF8 ("轮询 get_state.pluginsScanning=false 后用 load_plugin"));
        return okJson (o.get());
    }

    //---------------------------------------------------------- 播放
    if (tool == "play_selection")
    {
        if (audioBuffer == nullptr || sampleRate <= 0.0)
            return fail (juce::String::fromUTF8 ("还没有音频"));
        if (selFirst < 0 || selLast < selFirst)
            return fail (juce::String::fromUTF8 ("没有选区：先 select 或 set_selection_time"));
        playSelection();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("playing", playing.load());
        return okJson (o.get());
    }

    if (tool == "play_all")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        if (audioBuffer == nullptr || sampleRate <= 0.0)
            return fail (juce::String::fromUTF8 ("还没有音频"));
        playAll();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("playing", playing.load());
        o->setProperty ("layers", lastTimelineLayers);
        return okJson (o.get());
    }

    if (tool == "stop")
    {
        stopPlayback();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("playing", false);
        return okJson (o.get());
    }

    if (tool == "arm_loop")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        int idx = -1;
        if (! getIntArg ("momentIndex", idx))
            return fail (juce::String::fromUTF8 ("momentIndex 必须为整数（-1=解除）"));
        if (idx < 0)
        {
            const bool had = loopingMoment >= 0;
            if (had || playing.load())
                stopPlayback();   // 与界面再点紫色条一致：解除循环同时停播，不再死循环
            loopingMoment = -1;
            repaint();
            juce::DynamicObject::Ptr o (new juce::DynamicObject());
            o->setProperty ("disarmed", had);
            return okJson (o.get());
        }
        if (idx >= (int) moments.size())
            return fail (juce::String::fromUTF8 ("momentIndex 越界，当前已应用段共 ") + juce::String ((int) moments.size()) + juce::String::fromUTF8 (" 条"));
        playMomentLoop (idx);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("looping", playing.load());
        o->setProperty ("loopingMoment", loopingMoment);
        return okJson (o.get());
    }

    //---------------------------------------------------------- 工程
    if (tool == "save_project")
    {
        auto path = strArg ("path").unquoted();
        juce::File f = path.isEmpty() ? defaultProjectFile() : juce::File (path);
        if (f == juce::File() || f.isDirectory())
            return fail (juce::String::fromUTF8 ("无效的工程保存路径（请提供具体 .vmp 文件路径）"));
        juce::String err;
        if (! writeProjectFile (f, err))
            return fail (err.isNotEmpty() ? err : juce::String::fromUTF8 ("保存失败"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("path", f.getFullPathName());
        return okJson (o.get());
    }

    if (tool == "open_project")
    {
        if (pluginsScanning.load()) return fail (juce::String::fromUTF8 ("插件正在扫描，稍后再试"));
        const auto path = strArg ("path").unquoted();
        const juce::File f (path);
        if (path.isEmpty() || ! f.existsAsFile())
            return fail (juce::String::fromUTF8 ("找不到工程文件：") + path);
        // 非交互模式：缺音频时不弹模态框（避免永久锁死后续 MCP 调用），直接把原因回传给 Agent
        if (! loadProjectFile (f, false))
            return fail (statusLabel.getText().isNotEmpty()
                             ? statusLabel.getText()
                             : juce::String::fromUTF8 ("打开失败（不是有效的 .vmp 或文件损坏）"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("path", f.getFullPathName());
        o->setProperty ("wordCount", (int) words.size());
        o->setProperty ("momentCount", (int) moments.size());
        return okJson (o.get());
    }

    if (tool == "export")
    {
        const auto path = strArg ("path").unquoted();
        if (path.isEmpty())
            return fail (juce::String::fromUTF8 ("必须给出导出 WAV 的完整路径 path"));
        const auto pre = exportPrecheck();
        if (pre.isNotEmpty())
            return fail (pre);
        const juce::File out (path);
        if (out.isDirectory())
            return fail (juce::String::fromUTF8 ("导出路径不能是目录：") + out.getFullPathName());
        if (! out.getParentDirectory().exists())
            return fail (juce::String::fromUTF8 ("导出目录不存在：") + out.getParentDirectory().getFullPathName());
        // busy 先置位再起线程：wordThread 全局唯一，中途不许被识别抢占（见 startExportThread 注释）
        setBusy (true);
        startExportThread (out);
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("started", true);
        o->setProperty ("path", out.getFullPathName());
        o->setProperty ("hint", juce::String::fromUTF8 ("轮询 get_state 到 busy=false，然后核对文件存在与大小"));
        return okJson (o.get());
    }

    //---------------------------------------------------------- 设备 / 档位
    if (tool == "list_devices")
    {
        juce::Array<juce::var> arr;
        auto* cur = deviceManager.getCurrentDeviceTypeObject();
        for (auto* t : deviceManager.getAvailableDeviceTypes())
        {
            juce::DynamicObject::Ptr d (new juce::DynamicObject());
            d->setProperty ("type", t->getTypeName());
            juce::Array<juce::var> dv;
            for (const auto& n : t->getDeviceNames())
                dv.add (juce::var (n));
            d->setProperty ("devices", dv);
            d->setProperty ("active", t == cur);
            arr.add (juce::var (d.get()));
        }
        const auto setup = deviceManager.getAudioDeviceSetup();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("apiTypes", arr);
        o->setProperty ("current", deviceManager.getCurrentAudioDeviceType());
        o->setProperty ("currentDevice", setup.outputDeviceName);
        o->setProperty ("sampleRate", setup.sampleRate);
        o->setProperty ("bufferSize", setup.bufferSize);
        return okJson (o.get());
    }

    if (tool == "set_device")
    {
        const auto type = strArg ("type");
        const auto name = strArg ("name");
        double rate = 0.0;
        int bufSz = 0;
        if (args.hasProperty ("sampleRate") && (! getNumArg ("sampleRate", rate) || rate <= 0.0))
            return fail (juce::String::fromUTF8 ("sampleRate 必须为正数"));
        if (args.hasProperty ("bufferSize") && (! getIntArg ("bufferSize", bufSz) || bufSz <= 0))
            return fail (juce::String::fromUTF8 ("bufferSize 必须为正整数"));

        stopPlayback();   // 切换设备/采样率前停播，防止活跃插件链按旧采样率跑 DSP

        const auto prevType  = deviceManager.getCurrentAudioDeviceType();
        const auto prevSetup = deviceManager.getAudioDeviceSetup();

        if (type.isNotEmpty())
        {
            juce::String matchedType;
            for (auto* t : deviceManager.getAvailableDeviceTypes())
                if (t->getTypeName().equalsIgnoreCase (type)) { matchedType = t->getTypeName(); break; }
            if (matchedType.isEmpty())
                return fail (juce::String::fromUTF8 ("没有这种音频 API：") + type + juce::String::fromUTF8 ("（用 list_devices 看可选）"));
            // 传入精确大小写的 matchedType：JUCE setCurrentAudioDeviceType 区分大小写
            deviceManager.setCurrentAudioDeviceType (matchedType, true);
        }

        // 基于当前 setup 改字段：输入/输出通道掩码原样保留（--test-audiodev-pick 同套路）
        auto s = deviceManager.getAudioDeviceSetup();
        if (name.isNotEmpty()) s.outputDeviceName = name;
        if (rate > 0.0)  s.sampleRate = rate;
        if (bufSz > 0)   s.bufferSize = bufSz;

        const auto err = deviceManager.setAudioDeviceSetup (s, true);
        if (err.isNotEmpty())
        {
            // 打开失败回滚到切换前的 API 类型与配置
            if (prevType.isNotEmpty() && prevType != deviceManager.getCurrentAudioDeviceType())
                deviceManager.setCurrentAudioDeviceType (prevType, false);
            deviceManager.setAudioDeviceSetup (prevSetup, true);
            return fail (juce::String::fromUTF8 ("打开设备失败：") + err);
        }

        if (! selfTestRun)
            saveDeviceSettings();   // 自检（含 --mcp-selftest）不落盘，不污染用户存档

        const auto now = deviceManager.getAudioDeviceSetup();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("type", deviceManager.getCurrentAudioDeviceType());
        o->setProperty ("name", now.outputDeviceName);
        o->setProperty ("sampleRate", now.sampleRate);
        o->setProperty ("bufferSize", now.bufferSize);
        return okJson (o.get());
    }

    if (tool == "set_tier")
    {
        const auto tier = strArg ("tier").toLowerCase();
        if (tier != "cpu" && tier != "gpu")
            return fail (juce::String::fromUTF8 ("tier 必须是 gpu 或 cpu"));
#ifdef VM_CPU_ONLY
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("tier", "cpu");
        o->setProperty ("note", juce::String::fromUTF8 ("CPU-only 版固定 CPU 档，无需也不可调到 GPU"));
        return okJson (o.get());
#else
        // 纯 GPU 版：档位固定，不再接受切档（便携 GPU 包未随带 CPU 引擎与模型）。
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("tier", "gpu");
        o->setProperty ("note", juce::String::fromUTF8 ("纯 GPU 版固定 GPU 档，无需也不可调到 CPU；纯 CPU 请用 CPU 版便携包"));
        return okJson (o.get());
#endif
    }

    if (tool == "normalise_loudness")
    {
        bool restore = false;
        if (args.hasProperty ("restore"))
        {
            const auto rv = args.getProperty ("restore", juce::var());
            if (! rv.isBool()) return fail (juce::String::fromUTF8 ("restore 须为布尔值"));
            restore = (bool) rv;
        }
        double target = -16.0, range = 12.0;
        if (! getNumArg ("targetLufs", target)) target = -16.0;
        if (! getNumArg ("rangeDb", range))    range  = 12.0;
        target = juce::jlimit (-30.0, -6.0, target);
        range  = juce::jlimit (0.0, 24.0, range);

        const auto before = getLoudnessSummary();
        const auto msg = normaliseLoudness (target, range, restore);
        if (msg.isEmpty()) return fail (juce::String::fromUTF8 ("响度处理失败"));
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("targetLufs", target);
        o->setProperty ("rangeDb", range);
        o->setProperty ("restore", restore);
        o->setProperty ("summary", msg);
        o->setProperty ("changed", msg != before);
        return okJson (o.get());
    }

    //---------------------------------------------------------- 会话
    if (tool == "quit")
    {
        setStatus (juce::String::fromUTF8 ("MCP 请求退出应用"));
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("quitting", true);
        return okJson (o.get());
    }

    return fail (juce::String::fromUTF8 ("未知工具：") + tool);
}
