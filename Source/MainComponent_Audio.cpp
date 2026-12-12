#include "MainComponent.h"
#include "McpServer.h"
#include "LoudnessNormalise.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#if JUCE_WINDOWS
 #include <dwmapi.h>
 #undef max
 #undef min
#endif

//==============================================================================
// 电平 + 声像（中心 0 dB 的 balance 律）：复用 UiFonts.h 中的 vmApplyBalanceGainPan，
// 并对 >2 声道多输出设备镜像上混。
static void applyBalanceGainPan (juce::AudioBuffer<float>& b, float gainDb, float pan)
{
    const int chCount = b.getNumChannels();
    const int len     = b.getNumSamples();
    if (chCount <= 0 || len <= 0) return;

    vmApplyBalanceGainPan (b, 0, len, gainDb, pan);

    if (chCount > 2)
    {
        for (int ch = 2; ch < chCount; ++ch)
            b.copyFrom (ch, 0, b, ch & 1, 0, len);
    }
}

MainComponent::SelectedRangeSource::SelectedRangeSource (const juce::AudioBuffer<float>& b,
                                                        int start, int len, double sourceSampleRate,
                                                        std::vector<juce::AudioProcessor*> chainIn,
                                                        int pluginBlockSizeIn,
                                                        float gainDbIn, float panIn)
    : buffer (b), startSample (start), length (len), sampleRate (sourceSampleRate),
      chain (std::move (chainIn)), pluginBlockSize (juce::jmax (32, pluginBlockSizeIn))
{
    gainDbAtomic.store (gainDbIn);
    panAtomic.store (panIn);
    maxPluginChannels = 2;
    for (auto* p : chain)
        if (p != nullptr)
            maxPluginChannels = juce::jmax (maxPluginChannels,
                                            p->getTotalNumInputChannels(),
                                            p->getTotalNumOutputChannels());
}

void MainComponent::SelectedRangeSource::setMomentLayers (
        std::vector<MomentLayer> layers,
        std::vector<std::unique_ptr<juce::AudioPluginInstance>> ownedIn)
{
    std::sort (layers.begin(), layers.end(),
               [] (const MomentLayer& a, const MomentLayer& b) { return a.startSample < b.startSample; });

    maxPluginChannels = 2;
    for (const auto& L : layers)
        for (auto* p : L.instances)
            if (p != nullptr)
                maxPluginChannels = juce::jmax (maxPluginChannels,
                                                p->getTotalNumInputChannels(),
                                                p->getTotalNumOutputChannels());

    momentLayers   = std::move (layers);
    ownedInstances = std::move (ownedIn);
    timelineMode   = ! momentLayers.empty();
}

void MainComponent::SelectedRangeSource::prepareToPlay (int samplesPerBlockExpected, double outputSampleRate)
{
    outputRate = outputSampleRate > 0.0 ? outputSampleRate : sampleRate;
    hostBlockSize = juce::jmax (32, samplesPerBlockExpected);
    const int scratchLen = juce::jmax (hostBlockSize, pluginBlockSize) + 2048;
    const int scratchCh  = juce::jmax (2, maxPluginChannels);
    regionScratch.setSize (scratchCh, scratchLen, false, true, true);
    procScratch.setSize   (scratchCh, scratchLen, false, true, true);
}

void MainComponent::SelectedRangeSource::processChainSafe (
        const std::vector<juce::AudioProcessor*>& procs,
        juce::AudioBuffer<float>& ioBuf, int numSamples)
{
    if (procs.empty() || numSamples <= 0) return;

    int needed = 2;
    for (auto* p : procs)
        if (p != nullptr)
            needed = juce::jmax (needed, p->getTotalNumInputChannels(), p->getTotalNumOutputChannels());

    const int ioCh = ioBuf.getNumChannels();
    if (ioCh >= needed)
    {
        for (auto* p : procs)
            if (p != nullptr) { midi.clear(); p->processBlock (ioBuf, midi); }
        return;
    }

    // 单声道输出设备或含默认激活侧链总线的 VST3：凑齐通道数防 processBlock 指针越界
    if (procScratch.getNumChannels() < needed || procScratch.getNumSamples() < numSamples)
        procScratch.setSize (needed, numSamples + 2048, false, false, true);

    for (int ch = 0; ch < needed; ++ch)
    {
        if (ch < ioCh)
            procScratch.copyFrom (ch, 0, ioBuf, ch, 0, numSamples);
        else if (ch == 1 && ioCh == 1)
            procScratch.copyFrom (1, 0, ioBuf, 0, 0, numSamples);   // 单声道上混立体声送插件
        else
            procScratch.clear (ch, 0, numSamples);                  // 侧链等辅助总线喂静音
    }

    juce::AudioBuffer<float> procView (procScratch.getArrayOfWritePointers(), needed, 0, numSamples);
    for (auto* p : procs)
        if (p != nullptr) { midi.clear(); p->processBlock (procView, midi); }

    if (ioCh == 1 && needed >= 2)
    {
        float* dst = ioBuf.getWritePointer (0);
        const float* l = procView.getReadPointer (0);
        const float* r = procView.getReadPointer (1);
        for (int i = 0; i < numSamples; ++i) dst[i] = 0.5f * (l[i] + r[i]);
    }
    else
    {
        const int copyCh = juce::jmin (ioCh, needed);
        for (int ch = 0; ch < copyCh; ++ch)
            ioBuf.copyFrom (ch, 0, procView, ch, 0, numSamples);
    }
}

void MainComponent::SelectedRangeSource::getNextAudioBlock (const juce::AudioSourceChannelInfo& info)
{
    info.clearActiveBufferRegion();

    const int outCh = info.buffer->getNumChannels();
    const int srcCh = buffer.getNumChannels();
    if (outCh <= 0 || srcCh <= 0) return;

    // 源采样率与声卡采样率不一致时线性重取样（16k 素材在 48k 设备上也按原速播放）
    const double ratio = (outputRate > 0.0 && sampleRate > 0.0) ? sampleRate / outputRate : 1.0;
    double pos = position.load();
    const bool loops = looping.load();
    const int trapB = trapStart.load();
    const int trapE = trapEnd.load();

    // 循环陷阱：普通播放（loops=false）读到段尾就回绕段首。紫色循环段武装着时，
    // 从选区外播进来就会驻留在这段里，既不越过段尾继续播，也不触发 onFinished。
    const bool trapped = ! loops && trapE > trapB;
    if (trapped && pos >= (double) trapE)
    {
        // 上一块正好落在段尾（或陷阱刚设好时位置已在后面）：拉回循环段内
        pos = (double) trapB + std::fmod (pos - (double) trapE, (double) (trapE - trapB));
        position.store (pos);
        ++loopWraps;
    }

    const double remaining = (double) length - pos;

    int n = (loops || trapped) && length > 0 ? info.numSamples : 0;
    if (! loops && ! trapped && remaining > 0.0)
        n = juce::jmin (info.numSamples, (int) std::ceil (remaining / juce::jmax (1.0e-9, ratio)));

    // 陷阱内的逐样本回绕：越过段尾立刻折回段首。整块读满、不在接缝处留静音，
    // 听感和 loops=true 一样连续（与回绕循环无缝衔接）。
    auto wrapTrap = [trapB, trapE] (double sp)
    {
        return sp < (double) trapE ? sp
               : (double) trapB + std::fmod (sp - (double) trapE, (double) (trapE - trapB));
    };

    if (n > 0)
    {
        const int directCh = juce::jmin (outCh, juce::jmax (2, srcCh));
        const bool fastUnityCopy = ! loops && ! trapped
                                && std::abs (ratio - 1.0) < 1.0e-9
                                && std::abs (pos - std::round (pos)) < 1.0e-9;
        if (fastUnityCopy)
        {
            const int i0 = juce::jlimit (0, length, (int) std::round (pos));
            const int avail = juce::jmin (n, length - i0);
            for (int ch = 0; ch < directCh; ++ch)
            {
                const float* src = buffer.getReadPointer (juce::jmin (ch, srcCh - 1)) + startSample + i0;
                float* dst = info.buffer->getWritePointer (ch, info.startSample);
                if (avail > 0)
                    std::memcpy (dst, src, (size_t) avail * sizeof (float));
                for (int i = avail; i < n; ++i) dst[i] = 0.0f;
            }
        }
        else
        {
            for (int ch = 0; ch < directCh; ++ch)
            {
                const float* src = buffer.getReadPointer (juce::jmin (ch, srcCh - 1)) + startSample;
                float* dst = info.buffer->getWritePointer (ch, info.startSample);

                for (int i = 0; i < n; ++i)
                {
                    double sp = pos + i * ratio;
                    if (loops)        sp = std::fmod (sp, (double) length);
                    else if (trapped) sp = wrapTrap (sp);
                    const int i0 = juce::jlimit (0, length - 1, (int) sp);
                    int i1 = juce::jmin (length - 1, i0 + 1);
                    if (loops)
                        i1 = (i0 + 1) % length;
                    else if (trapped && i0 + 1 >= trapE)
                        i1 = juce::jlimit (0, length - 1, trapB);
                    const float f = (float) (sp - (double) i0);
                    const float a = src[i0];
                    dst[i] = a + (src[i1] - a) * f;
                }
            }
        }

        // 多输出设备剩余声道镜像上混
        for (int ch = directCh; ch < outCh; ++ch)
        {
            float* dst = info.buffer->getWritePointer (ch, info.startSample);
            const float* src = info.buffer->getReadPointer (juce::jmin (ch & 1, directCh - 1), info.startSample);
            for (int i = 0; i < n; ++i) dst[i] = src[i];
        }

        if (timelineMode)
        {
            // 整段播放：音乐随时间推进，进入哪个 Moment 的区间就用它自己的插件链与
            // 电平/声像，区间之外走干声。一个声卡块可能跨越区间边界，按边界切块处理，
            // 每块只在自身链的块长上限内分块，避免超长块搞崩插件。
            const int maxChunk = juce::jmin (hostBlockSize, pluginBlockSize);
            const double segBegin = pos;
            const double segEnd   = pos + (double) n * ratio;

            int off = 0;
            while (off < n)
            {
                // 陷阱里 cur 要按回绕后的真实位置选层：越过段尾折回段首后，
                // 读到的音频在循环段内，挂的也必须是这段自己的链。
                const double curRaw = segBegin + (double) off * ratio;
                const double cur = trapped ? wrapTrap (curRaw) : curRaw;

                const MomentLayer* lay = nullptr;
                double chunkEnd = segEnd;
                // 若处于循环陷阱内且尚未到达 trapE，切块终点不得越过 trapE，否则会吞掉回绕后段首的层
                if (trapped && cur < (double) trapE)
                    chunkEnd = juce::jmin (chunkEnd, (double) trapE);
                for (const auto& L : momentLayers)
                {
                    const double lB = (double) (L.startSample     - startSample);
                    const double lE = (double) (L.endSample       - startSample);
                    const double lC0 = (double) (L.coreStartSample - startSample);
                    const double lC1 = (double) (L.coreEndSample   - startSample);
                    if (lE <= cur)      continue;           // 已过去
                    if (lB >= chunkEnd) break;              // 还没到
                    if (cur >= lB)
                    {
                        lay = &L;
                        chunkEnd = juce::jmin (chunkEnd, lE);
                        // 核心段首尾也要切块：前导 / 核心 / 尾巴三种处理各不相同
                        if (cur < lC1) chunkEnd = juce::jmin (chunkEnd, lC1);
                        if (cur < lC0) chunkEnd = juce::jmin (chunkEnd, lC0);
                    }
                    else
                    {
                        chunkEnd = juce::jmin (chunkEnd, lB);              // 区间前的干声
                    }
                    break;
                }

                int len = (int) std::ceil ((chunkEnd - cur) / juce::jmax (1.0e-9, ratio));
                len = juce::jlimit (1, juce::jmin (maxChunk, n - off), len);

                if (lay != nullptr)
                {
                    const bool lead = cur <  (double) (lay->coreStartSample - startSample);
                    const bool tail = cur >= (double) (lay->coreEndSample   - startSample);

                    juce::AudioBuffer<float> view (info.buffer->getArrayOfWritePointers(), outCh,
                                                   info.startSample + off, len);

                    if (lead || tail)
                    {
                        if (regionScratch.getNumChannels() < outCh
                            || regionScratch.getNumSamples() < len)
                            regionScratch.setSize (outCh, len + 2048, false, false, true);
                    }

                    if (lead)
                    {
                        // 前导：真音频单独喂链让插件进入状态，输出保持干声不动——
                        // 与离线导出同律（写回从核心起点开始，不向后多染前一段的 50ms）。
                        for (int ch = 0; ch < outCh; ++ch)
                            regionScratch.copyFrom (ch, 0, view, ch, 0, len);
                        juce::AudioBuffer<float> proc (regionScratch.getArrayOfWritePointers(),
                                                       outCh, 0, len);
                        processChainSafe (lay->instances, proc, len);
                    }
                    else if (tail)
                    {
                        // 尾巴：段尾起插件链只喂静音，输出即这一段自己的混响/延迟余响，
                        // 套上电平/声像后叠加回干声——后续未选中的台词不再被这条链处理。
                        for (int ch = 0; ch < outCh; ++ch)
                            regionScratch.copyFrom (ch, 0, view, ch, 0, len);
                        view.clear();
                        processChainSafe (lay->instances, view, len);
                        if (lay->hasGainPan)
                            applyBalanceGainPan (view, lay->gainDb, lay->pan);
                        for (int ch = 0; ch < outCh; ++ch)
                        {
                            float* d = view.getWritePointer (ch);
                            const float* s = regionScratch.getReadPointer (ch);
                            for (int i = 0; i < len; ++i) d[i] += s[i];
                        }
                    }
                    else
                    {
                        processChainSafe (lay->instances, view, len);

                        if (lay->hasGainPan)
                            applyBalanceGainPan (view, lay->gainDb, lay->pan);
                    }
                }

                off += len;
            }
        }
        else
        {
            // 单段试听：整块串行过当前选区的插件链（按插件 prepare 时的块长分块）
            if (! chain.empty())
            {
                const int maxChunk = juce::jmin (hostBlockSize, pluginBlockSize);
                for (int off = 0; off < n; off += maxChunk)
                {
                    const int m = juce::jmin (maxChunk, n - off);
                    juce::AudioBuffer<float> view (info.buffer->getArrayOfWritePointers(), outCh,
                                                   info.startSample + off, m);
                    processChainSafe (chain, view, m);
                }
            }

            // 插件链之后套用该 Moment 的电平与声像（atomic 读取：拖动推子实时生效）
            {
                juce::AudioBuffer<float> view (info.buffer->getArrayOfWritePointers(), outCh,
                                               info.startSample, n);
                applyBalanceGainPan (view, gainDbAtomic.load(), panAtomic.load());
            }
        }

        const double advanced = pos + n * ratio;
        if (loops)
        {
            if (advanced >= (double) length) ++loopWraps;   // 本块跨过了段尾：确实回绕了一次
            position.store (std::fmod (advanced, (double) length));
        }
        else
        {
            if (trapped && advanced >= (double) trapE)
            {
                // 抵达循环段尾：回绕到段首继续（驻留循环），不算播完
                position.store ((double) trapB + std::fmod (advanced - (double) trapE,
                                                            (double) (trapE - trapB)));
                ++loopWraps;
            }
            else
            {
                position.store (advanced);
            }
        }
        blocksPulled.fetch_add (1, std::memory_order_relaxed);
    }

    if (! loops && ! trapped && position.load() >= (double) length && onFinished
        && ! finishedFired.exchange (true))   // 越过末尾后每个块都命中，只放行第一次
        onFinished();
}

double MainComponent::SelectedRangeSource::getCurrentSec() const
{
    return (startSample + position.load()) / sampleRate;
}

double MainComponent::getDeviceSampleRate() const
{
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        if (dev->getCurrentSampleRate() > 0.0)
            return dev->getCurrentSampleRate();
    return sampleRate > 0.0 ? sampleRate : 48000.0;
}

int MainComponent::getDeviceBlockSize() const
{
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        return juce::jmax (32, dev->getCurrentBufferSizeSamples());
    return 512;
}

void MainComponent::attachPlayback (std::unique_ptr<SelectedRangeSource> src, int startSample)
{
    // 接管前先摘干净上一段：音频回调必须先卸掉，才能安全取回整段播放持有的实例。
    if (audioCallbackAdded)
    {
        deviceManager.removeAudioCallback (&sourcePlayer);
        audioCallbackAdded = false;
    }
    sourcePlayer.setSource (nullptr);
    if (playbackSource != nullptr)
        retireInstances (playbackSource->takeOwnedInstances());

    const unsigned gen = ++playbackGeneration;
    playbackSource = std::move (src);

    juce::Component::SafePointer<MainComponent> safeThis (this);
    playbackSource->onFinished = [safeThis, gen]
    {
        // 播放完毕只摘掉回调，不立刻 delete source，避免音频线程尾部竞态。
        // 消息真正跑起来时 MainComponent 可能已经析构，也可能用户已经切到下一段播放：
        // 两种情况都必须直接忽略，否则会把新播放的回调一起摘掉（表现为按了没声）。
        juce::MessageManager::callAsync ([safeThis, gen]
        {
            if (safeThis == nullptr || safeThis->playbackGeneration != gen) return;

            if (safeThis->audioCallbackAdded)
            {
                safeThis->deviceManager.removeAudioCallback (&safeThis->sourcePlayer);
                safeThis->audioCallbackAdded = false;
            }
            safeThis->sourcePlayer.setSource (nullptr);
            safeThis->playing.store (false);

            // 这一轮整段播放用完的实例回退休池，下次复用而不是重建
            if (safeThis->playbackSource != nullptr)
                safeThis->retireInstances (safeThis->playbackSource->takeOwnedInstances());

            safeThis->repaint (safeThis->waveArea);
        });
    };
    sourcePlayer.setSource (playbackSource.get());
    if (!audioCallbackAdded)
    {
        deviceManager.addAudioCallback (&sourcePlayer);
        audioCallbackAdded = true;
    }
    playing.store (true);
    playheadSec = startSample / sampleRate;
    repaint (waveArea);
}

void MainComponent::startPlaybackRange (int startSample, int lenSamples,
                                        std::vector<juce::AudioProcessor*> chain,
                                        float gainDb, float pan, bool loop)
{
    stopPlayback();

    const double outRate = getDeviceSampleRate();
    const int devBlock = getDeviceBlockSize();

    for (auto* p : chain)
    {
        p->setPlayConfigDetails (2, 2, outRate, devBlock);
        p->prepareToPlay (outRate, devBlock);
    }

    auto src = std::make_unique<SelectedRangeSource> (*audioBuffer, startSample, lenSamples,
                                                      sampleRate, std::move (chain),
                                                      devBlock, gainDb, pan);
    src->setLooping (loop);
    attachPlayback (std::move (src), startSample);
}

void MainComponent::playAll()
{
    if (audioBuffer == nullptr || sampleRate <= 0.0 || audioBuffer->getNumSamples() <= 0)
        return;

    // 从播放头位置开始（没放过则从 0）。整段播放按时间轴逐段套效果：
    // 和离线导出一样，遇到已应用 Moment 的区间就用那一段自己的插件链与电平/声像。
    const int total = audioBuffer->getNumSamples();
    int s = juce::jlimit (0, total - 1, (int) (playheadSec * sampleRate));
    if (total - s <= 1)   // 指针已贴在末尾：只剩 1 个样本等于按了没反应，回到开头重播
    {
        s = 0;
        playheadSec = 0.0;
    }

    // 值快照：播放期间界面线程改 moments 不会影响本次播放（与渲染链路同一约定）
    std::vector<BakedMoment> baked;
    double armedA = 0.0, armedB = 0.0;
    int filterStart = s;
    if (loopingMoment >= 0 && loopingMoment < (int) moments.size())
    {
        const auto& lm = moments[(size_t) loopingMoment];
        if (lm.applied && lm.end > lm.start)
        {
            armedA = lm.start;
            armedB = lm.end;
            const int aSample = juce::jlimit (0, total, (int) (armedA * sampleRate));
            const int bSample = juce::jlimit (0, total, (int) (armedB * sampleRate));
            // 播放头停在武装循环段内部再续播时，必须保留武装段起点用于回绕
            if (s >= aSample && s < bSample)
                filterStart = juce::jmin (filterStart, aSample);
        }
    }
    for (const auto& m : moments)
        if (m.applied && m.end > m.start && (int) (m.end * sampleRate) > filterStart)
            baked.push_back (m);

    startPlaybackTimeline (s, total - s, baked, armedA, armedB);
}

void MainComponent::startPlaybackTimeline (int startSample, int lenSamples,
                                           const std::vector<BakedMoment>& baked,
                                           double armedStart, double armedEnd)
{
    stopPlayback();

    const double outRate = getDeviceSampleRate();
    const int devBlock = getDeviceBlockSize();

    const int total = audioBuffer->getNumSamples();
    if (total <= 0) return;

    // 若起播点落在武装循环段内部，让播放源的起点退回循环段起点，并把初始位置设为
    // (startSample - sourceStart)：声音仍立刻从播放头处续播，到段尾则完整回绕回武装段首。
    int sourceStart = startSample;
    double initialRelPos = 0.0;
    if (armedEnd > armedStart)
    {
        const int aSample = juce::jlimit (0, total, (int) (armedStart * sampleRate));
        const int bSample = juce::jlimit (0, total, (int) (armedEnd   * sampleRate));
        if (startSample > aSample && startSample < bSample)
        {
            sourceStart   = aSample;
            initialRelPos = (double) (startSample - aSample);
        }
    }
    const int sourceLen = juce::jlimit (0, total - sourceStart, lenSamples + (startSample - sourceStart));
    if (sourceLen <= 0) return;

    std::vector<SelectedRangeSource::MomentLayer> layers;
    std::vector<std::unique_ptr<juce::AudioPluginInstance>> owned;
    juce::StringArray failures;

    // 先把各段按时间排序，并把处理区间放宽到与离线导出一致：
    // 段前 0.05s 前导（让压缩/前视类插件提前进入状态）、段后 1.5s 尾巴
    // （延迟、混响自然收尾）。尾巴不越过下一段的起点，也不反过来偷切本段核心语音。
    struct Span { int idx, a0, b0, a, b; };
    std::vector<Span> spans;
    spans.reserve (baked.size());
    for (int i = 0; i < (int) baked.size(); ++i)
    {
        const auto& m = baked[(size_t) i];
        const int a = juce::jlimit (0, total, (int) (m.start * sampleRate));
        const int b = juce::jlimit (0, total, (int) (m.end   * sampleRate));
        if (b > a) spans.push_back ({ i, a, b, a, b });
    }

    std::sort (spans.begin(), spans.end(),
               [] (const Span& x, const Span& y) { return x.a0 < y.a0; });

    const int padLen  = (int) (0.05 * sampleRate);
    const int tailLen = (int) (1.50 * sampleRate);

    for (size_t k = 0; k < spans.size(); ++k)
    {
        // 下一段前导只能挤占本段尾巴，绝不得侵蚀本段核心 [a0, b0)
        const int aNext = (k + 1 < spans.size())
                              ? juce::jmax (spans[k].b0, juce::jmax (0, spans[k + 1].a0 - padLen))
                              : total;

        int a = juce::jmax (0, spans[k].a0 - padLen);
        int b = juce::jmin (total, spans[k].b0 + tailLen);
        if (k + 1 < spans.size()) b = juce::jmin (b, aNext);           // 尾巴到下一段前导为止
        if (k > 0)                a = juce::jmax (a, spans[k - 1].b);  // 不压住上一段
        if (b <= a) { a = spans[k].a0; b = spans[k].b0; }              // 极端重叠时退回原区间

        spans[k].a = a;
        spans[k].b = b;
    }

    for (const auto& sp : spans)
    {
        const auto& m = baked[(size_t) sp.idx];

        SelectedRangeSource::MomentLayer lay;
        lay.startSample = sp.a;
        lay.endSample   = sp.b;
        lay.coreStartSample = juce::jlimit (sp.a, sp.b, sp.a0);  // 语音真实首样本
        lay.coreEndSample   = juce::jlimit (sp.a, sp.b, sp.b0);  // 语音真实尾样本：此后链喂静音

        lay.gainDb = m.gainDb;
        lay.pan    = m.pan;
        lay.hasGainPan = (std::abs (juce::Decibels::decibelsToGain (m.gainDb, -96.0f) - 1.0f) > 1.0e-6f)
                         || (std::abs (m.pan) > 1.0e-6f);

        // 按快照重建该段的插件链（独立实例，不影响界面上正在用的机架）
        for (const auto& slot : m.slots)
        {
            if (! slotRenders (slot)) continue;   // 空槽与被临时禁用的槽都不进渲染链

            auto desc = knownPluginList.getTypeForIdentifierString (slot.identifier);
            if (desc == nullptr)
            {
                failures.addIfNotAlreadyThere (slot.name.isEmpty() ? slot.identifier : slot.name);
                continue;
            }

            juce::String error;
            auto inst = acquirePluginInstance (*desc,
                                    outRate > 0.0 ? outRate : 48000.0, devBlock, error);
            if (inst == nullptr)
            {
                failures.addIfNotAlreadyThere (desc->name);
                continue;
            }

            // 严格遵守安全初始化顺序：enableAllBuses → setPlayConfigDetails → prepareToPlay → setStateInformation
            // 禁止在 prepare 之前灌状态（iZotope iZRelay 在未 prepare 灌状态后极易崩溃）。
            inst->enableAllBuses();
            inst->setPlayConfigDetails (2, 2, outRate, devBlock);
            inst->prepareToPlay (outRate, devBlock);
            if (slot.state.getSize() > 0)
                inst->setStateInformation (slot.state.getData(), (int) slot.state.getSize());

            lay.instances.push_back (inst.get());
            owned.push_back (std::move (inst));
        }

        // 既没有插件、电平/声像也是默认值的段，播放时等同干声，不必占一个区间
        if (! lay.instances.empty() || lay.hasGainPan)
            layers.push_back (std::move (lay));
    }

    const int layerCount = (int) layers.size();
    lastTimelineLayers  = layerCount;
    lastTimelinePlugins = (int) owned.size();

    auto src = std::make_unique<SelectedRangeSource> (*audioBuffer, sourceStart, sourceLen,
                                                      sampleRate,
                                                      std::vector<juce::AudioProcessor*>{},
                                                      devBlock, 0.0f, 0.0f);
    if (layerCount > 0)
        src->setMomentLayers (std::move (layers), std::move (owned));

    // 武装着的循环段：整段播放从外面播进来就驻留在该段（陷阱区间按源内相对样本）
    if (armedEnd > armedStart)
    {
        const int trapB = (int) (armedStart * sampleRate) - sourceStart;
        const int trapE = (int) (armedEnd   * sampleRate) - sourceStart;
        if (trapE > trapB && trapE > 0 && trapB < sourceLen)
            src->setLoopTrap (juce::jmax (0, trapB), juce::jmin (sourceLen, trapE));
    }
    if (initialRelPos > 0.0)
        src->setInitialPosition (initialRelPos);

    attachPlayback (std::move (src), startSample);

    {
        juce::String msg = layerCount > 0
                         ? juce::String::fromUTF8 ("整段播放 · 已按时间轴挂上 ")
                               + juce::String (layerCount) + juce::String::fromUTF8 (" 段效果")
                         : juce::String::fromUTF8 ("整段播放 · 没有已应用的效果段，播的是干声");
        if (! failures.isEmpty())
            msg += juce::String::fromUTF8 ("；这些插件没能加载，已跳过：")
                 + failures.joinIntoString ("、");
        setStatus (msg);
    }
}

void MainComponent::playSelection()
{
    if (audioBuffer == nullptr || sampleRate <= 0.0 || selFirst < 0 || selLast < selFirst)
        return;

    const int s = juce::jlimit (0, audioBuffer->getNumSamples(), (int) (selStart * sampleRate));
    const int e = juce::jlimit (s, audioBuffer->getNumSamples(), (int) (selEnd   * sampleRate));
    if (e <= s) return;

    // 当前选区的插件链：以声卡采样率与块长准备，插上就能听到效果
    std::vector<juce::AudioProcessor*> chain;
    for (auto& slot : current.slots)
        if (slot.instance != nullptr && ! slot.bypassed)   // 禁用的槽不进链路
            chain.push_back (slot.instance.get());

    startPlaybackRange (s, e - s, std::move (chain), current.gainDb, current.pan);
}

void MainComponent::playMomentLoop (int momentIndex)
{
    if (audioBuffer == nullptr || sampleRate <= 0.0 || momentIndex < 0
        || momentIndex >= (int) moments.size()) return;

    const auto m = moments[(size_t) momentIndex];
    const int s = juce::jlimit (0, audioBuffer->getNumSamples(), (int) (m.start * sampleRate));
    const int e = juce::jlimit (s, audioBuffer->getNumSamples(), (int) (m.end * sampleRate));
    if (e <= s)
    {
        setStatus (juce::String::fromUTF8 ("这段记录的时间区间是空的，循环不了，重新「应用」一次吧"));
        return;
    }

    stopPlayback();
    loadMomentChain (m);
    chainMomentFirst = m.firstWord;
    chainMomentLast = m.lastWord;
    current.gainDb = m.gainDb;
    current.pan = m.pan;
    syncGainPanControls();
    selFirst = m.firstWord;
    selLast = m.lastWord;
    selStart = m.start;
    selEnd = m.end;
    preciseSelection = true;

    std::vector<juce::AudioProcessor*> chain;
    for (auto& slot : current.slots)
        if (slot.instance != nullptr && ! slot.bypassed)
            chain.push_back (slot.instance.get());
    startPlaybackRange (s, e - s, std::move (chain), m.gainDb, m.pan, true);
    loopingMoment = momentIndex;
    setStatus (juce::String::fromUTF8 ("循环播放 · ") + juce::String (m.start, 1)
               + "s - " + juce::String (m.end, 1) + "s");
    repaint();
}

int MainComponent::momentAtLoopBar (juce::Point<int> screenPoint) const
{
    if (moments.empty() || ! waveArea.contains (screenPoint))
        return -1;

    // 命中带 = 色条本身 + 上方 loopBarGrabAbove 像素（见 loopBarH 注释）。色条紧贴
    // 词条行，向下扩会把「点词」抢走，所以只向上要空间。
    const int top = loopBarTop() - loopBarGrabAbove;
    if (screenPoint.y < top || screenPoint.y >= loopBarTop() + loopBarH)
        return -1;

    const double t = xToWaveTime (screenPoint.x);
    for (int i = (int) moments.size() - 1; i >= 0; --i)
    {
        const auto& m = moments[(size_t) i];
        if (m.applied && m.end > m.start && t >= m.start && t < m.end)
            return i;
    }
    return -1;
}

void MainComponent::stopPlayback()
{
    ++playbackGeneration;   // 已投递但尚未执行的 onFinished 一律作废
    // 注意：不清 loopingMoment——紫色循环段是「武装态」，停播后仍保持，
    // 这样空格从别处起播时会按 setLoopTrap 的约定驻留回这段。
    if (audioCallbackAdded)
    {
        deviceManager.removeAudioCallback (&sourcePlayer);
        audioCallbackAdded = false;
    }
    sourcePlayer.setSource (nullptr);
    // 整段播放的插件实例回退休池（回调已摘，插件不会再被音频线程碰到）
    if (playbackSource != nullptr)
        retireInstances (playbackSource->takeOwnedInstances());
    playbackSource.reset();
    playing.store (false);
    repaint (waveArea);
}

bool MainComponent::keyPressed (const juce::KeyPress& key)
{
    if (key == juce::KeyPress::spaceKey)   // 空格：整段播放 / 停止
    {
        togglePlayFromPlayhead();
        return true;
    }
    return false;
}

// 空格与「▶ 播放」按钮共用。焦点在搜索框时按键走 SearchEditor::keyPressed 的那条路，
// 两边都汇到这里，行为完全一致。
void MainComponent::togglePlayFromPlayhead()
{
    if (audioBuffer == nullptr || sampleRate <= 0.0)
    {
        setStatus (juce::String::fromUTF8 ("请先导入音频"));
        return;
    }
    if (playing.load()) stopPlayback();
    else                playAll();
}

int MainComponent::getPlayingWordIndex() const
{
    if (! playing.load() || words.empty()) return -1;
    auto it = std::upper_bound (words.begin(), words.end(), playheadSec,
                                [] (double val, const Word& w) { return val < w.start; });
    if (it == words.begin())
        return (playheadSec >= words[0].start && playheadSec <= words[0].end) ? 0 : -1;
    const int prevIdx = (int) std::distance (words.begin(), it) - 1;
    for (int i = prevIdx; i >= juce::jmax (0, prevIdx - 4); --i)
        if (playheadSec >= words[(size_t) i].start && playheadSec <= words[(size_t) i].end)
            return i;
    return -1;
}


//==============================================================================
void MainComponent::importAudio()
{
    if (busy.load() || importChooser != nullptr) return;

    // JUCE 9 默认关闭模态循环，改用异步文件选择器。选择器各入口分持有，且防重入覆写。
    importChooser = std::make_unique<juce::FileChooser> (
        juce::String::fromUTF8("选择角色干声"), juce::File {}, "*.wav;*.flac;*.aiff;*.aif;*.mp3;*.ogg");

    juce::Component::SafePointer<MainComponent> safeThis (this);
    auto* rawFc = importChooser.get();
    importChooser->launchAsync (
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [safeThis, rawFc] (const juce::FileChooser& fc)
        {
            if (safeThis == nullptr) return;
            const auto result = fc.getResult();
            if (safeThis->importChooser.get() == rawFc)
                safeThis->importChooser.reset();
            if (result.existsAsFile())
                safeThis->importAudioFile (result);
        });
}

bool MainComponent::importAudioFile (const juce::File& file)
{
    // 识别 / 渲染期间禁止换素材：后台线程正在读 audioBuffer 与 moments
    if (busy.load())
    {
        setStatus (juce::String::fromUTF8 ("当前有后台任务在跑，完成后再导入音频"));
        return false;
    }

    std::unique_ptr<juce::AudioFormatReader> reader (formatManager.createReaderFor (file));
    if (reader == nullptr)
    {
        setStatus (juce::String::fromUTF8("无法读取音频：") + file.getFileName());
        return false;
    }
    if (reader->numChannels == 0 || reader->sampleRate <= 0.0
        || reader->lengthInSamples <= 0 || reader->lengthInSamples > (juce::int64) INT_MAX)
    {
        setStatus (juce::String::fromUTF8("音频元数据异常或为空：") + file.getFileName());
        return false;
    }

    // 必须先停播 + 清缩略图再换 buffer：音频线程与 AudioThumbnail 后台线程都在引用旧 audioBuffer
    stopPlayback();
    thumbnail.clear();

    const int numCh = (int) reader->numChannels;
    const int numSamples = (int) reader->lengthInSamples;
    std::unique_ptr<juce::AudioBuffer<float>> nextBuf;
    try
    {
        nextBuf = std::make_unique<juce::AudioBuffer<float>> (numCh, numSamples);
    }
    catch (...)
    {
        setStatus (juce::String::fromUTF8("内存不足，无法加载音频：") + file.getFileName());
        return false;
    }
    if (! reader->read (nextBuf.get(), 0, numSamples, 0, true, true))
    {
        setStatus (juce::String::fromUTF8("读取音频采样失败：") + file.getFileName());
        return false;
    }

    sampleRate  = reader->sampleRate;
    audioBuffer = std::move (nextBuf);
    originalAudioBuffer.reset();   // 换素材：丢掉上一份的响度备份
    loudnessSummary = {};
    ++thumbnailGeneration;

    // 结合文件路径哈希 + 修改时间 + 长度 + 编辑代数，避免同时间戳文件在
    // thumbnailCache 中碰撞；generation 让每次响度改写都强制重建波形。
    const juce::int64 thumbHash = file.getFullPathName().hashCode64()
                                  ^ (juce::int64) file.getLastModificationTime().toMilliseconds()
                                  ^ ((juce::int64) numSamples << 17)
                                  ^ ((juce::int64) thumbnailGeneration << 47);
    thumbnail.setSource (audioBuffer.get(), sampleRate, thumbHash);
    fitWaveAll();
    zoomOutButton.setVisible (true);
    zoomInButton.setVisible  (true);
    zoomFitButton.setVisible (true);
    currentAudioFile = file;
    currentProjectFile = {};   // 换了素材就和原工程脱钩，别再悄悄覆盖旧 .vmp
    playheadSec = 0.0;
    for (auto& s : current.slots) releaseSlot (s, true);
    current = Moment {};
    words.clear();
    wordPunct.clear();
    invalidateSearchIndex();
    phrases.clear();
    transcriptText = {};
    moments.clear();
    loopingMoment = -1;        // 换了素材，武装的循环段自然失效
    selFirst = selLast = -1;
    preciseSelection = false;
    caretWord = -1;
    selStart = selEnd = 0.0;
    invalidateChainLink();
    syncGainPanControls();
    refreshSlotButtons();
    refreshTranscript();
    wordViewport.setViewPosition (0, 0);

    // 试听按声卡采样率跑插件、导出按文件采样率跑：两边不一致时同一套参数的听感会
    // 不一样。导入时尽量把声卡切到素材采样率，切不动就在状态栏说明差异。
    const bool rateAligned = alignDeviceToSampleRate (sampleRate);

    setStatus (juce::String::fromUTF8("已导入：") + file.getFileName()
               + "  |  " + juce::String (sampleRate, 0) + " Hz"
               + "  |  " + juce::String ((double) numSamples / sampleRate, 2) + juce::String::fromUTF8(" 秒")
               + (rateAligned ? juce::String()
                              : juce::String::fromUTF8("  |  注意：声卡不支持该采样率，试听与导出可能有细微差异")));
    return true;
}

juce::String MainComponent::normaliseLoudness (double targetLufs, double rangeDb, bool restore)
{
    if (busy.load()) return juce::String::fromUTF8 ("后台任务进行中，稍后再处理响度");
    if (audioBuffer == nullptr || sampleRate <= 0.0 || audioBuffer->getNumSamples() <= 0)
        return juce::String::fromUTF8 ("先导入一条干声，再处理响度");

    // 与换 buffer 同律：停播 + 先清缩略图，音频线程与缩略图后台线程都不能再引用旧采样
    stopPlayback();
    thumbnail.clear();

    if (restore)
    {
        if (originalAudioBuffer == nullptr)
            return juce::String::fromUTF8 ("还没有响度处理记录，无需恢复");
        audioBuffer = std::move (originalAudioBuffer);
        originalAudioBuffer.reset();
        loudnessSummary = juce::String::fromUTF8 ("已恢复导入时的原始响度");
    }
    else
    {
        if (originalAudioBuffer == nullptr)
        {
            // 首次处理：留一份完整备份，右键可无损还原
            originalAudioBuffer = std::make_unique<juce::AudioBuffer<float>> (
                audioBuffer->getNumChannels(), audioBuffer->getNumSamples());
            originalAudioBuffer->copyFrom (0, 0, *audioBuffer, 0, 0, audioBuffer->getNumSamples());
            for (int ch = 1; ch < audioBuffer->getNumChannels(); ++ch)
                originalAudioBuffer->copyFrom (ch, 0, *audioBuffer, ch, 0, audioBuffer->getNumSamples());
        }

        targetLufs = juce::jlimit (-30.0, -6.0, targetLufs);
        rangeDb    = juce::jlimit (0.0, 24.0, rangeDb);
        const auto r = vmLoudness::normalise (*audioBuffer, sampleRate, targetLufs, rangeDb);
        if (! r.ok) return juce::String::fromUTF8 ("响度处理失败：音频数据异常");

        loudnessSummary = juce::String::fromUTF8 ("响度已拉平")
            + juce::String::fromUTF8 (" | 目标 ") + juce::String (targetLufs, 0) + " LUFS"
            + juce::String::fromUTF8 (" | 段间差 ") + juce::String (r.beforeSpreadDb, 1)
            + " → " + juce::String (r.afterSpreadDb, 1) + " dB"
            + juce::String::fromUTF8 (" | 整体 ") + juce::String (r.beforeLufs, 1)
            + " → " + juce::String (r.afterLufs, 1) + " LUFS"
            + (r.ceilingTrimDb < -0.01
               ? juce::String::fromUTF8 (" | 峰值保护 ") + juce::String (r.ceilingTrimDb, 1) + " dB"
               : juce::String());
    }

    // generation 递增 → 换 hash → thumbnailCache  miss → AudioThumbnail 重扫，波形立即可见
    ++thumbnailGeneration;
    const juce::int64 thumbHash = currentAudioFile.getFullPathName().hashCode64()
                                  ^ (juce::int64) currentAudioFile.getLastModificationTime().toMilliseconds()
                                  ^ ((juce::int64) audioBuffer->getNumSamples() << 17)
                                  ^ ((juce::int64) thumbnailGeneration << 47);
    thumbnail.setSource (audioBuffer.get(), sampleRate, thumbHash);
    repaint();
    return loudnessSummary;
}

//==============================================================================
//==============================================================================
// 阶段 4：Python 脚本路径与解释器
juce::File MainComponent::getScript (const juce::String& name)
{
    // 脚本固定在可执行文件同级目录下的 scripts/，便于整包分发
    auto exeDir = juce::File::getSpecialLocation (juce::File::currentExecutableFile)
                      .getParentDirectory();
    return exeDir.getChildFile ("scripts").getChildFile (name);
}

juce::String MainComponent::getPythonExe()
{
    // 便携版优先：EXE 同级 python\python.exe（整包拷走即可用）；
    // 否则退回系统 Python（脚本只依赖标准库 + ffmpeg）
    auto local = juce::File::getSpecialLocation (juce::File::currentExecutableFile)
                     .getParentDirectory().getChildFile ("python").getChildFile ("python.exe");
    if (local.existsAsFile())
        return local.getFullPathName();

    const juce::File py312 ("C:\\Python312\\python.exe");
    if (py312.existsAsFile())
        return py312.getFullPathName();
    return "python"; // 走 PATH
}

void MainComponent::setBusy (bool b)
{
    busy.store (b);
    importButton.setEnabled (!b);
    loudnessButton.setEnabled (!b);
    asrButton.setEnabled (!b);
    pluginsButton.setEnabled (!b);
    audioDeviceButton.setEnabled (!b);
    exportButton.setEnabled (!b);
    saveButton.setEnabled (!b);
    openButton.setEnabled (!b);
    applyButton.setEnabled (!b);
    removeButton.setEnabled (!b);
    resetButton.setEnabled (!b);
    playAllButton.setEnabled (!b);
    pauseAllButton.setEnabled (!b);
    for (auto& sb : slotButtons)   sb.setEnabled (!b);
    for (auto& bb : bypassButtons) bb.setEnabled (!b);
    levelSlider.setEnabled (!b);
    panSlider.setEnabled (!b);
}

// 脚本协议按制表符分字段，且允许说明为空（线性 UTF-8 扫描，避免 JUCE operator[] O(N²)）
static juce::StringArray splitTabs (const juce::String& line)
{
    juce::StringArray out;
    auto start = line.getCharPointer();
    auto cur = start;
    while (! cur.isEmpty())
    {
        if (*cur == '\t')
        {
            out.add (juce::String (start, cur));
            ++cur;
            start = cur;
        }
        else
        {
            ++cur;
        }
    }
    out.add (juce::String (start, cur));
    return out;
}

void MainComponent::readProgressInto (const std::shared_ptr<AsrState>& state)
{
    if (state == nullptr || ! state->progressFile.existsAsFile()) return;

    // 文件大小未增长时不重复全量打开/解析（进度文件只追加写）
    const juce::int64 fileSize = state->progressFile.getSize();
    {
        std::lock_guard<std::mutex> l (state->lock);
        if (fileSize == state->lastReadSize) return;
        state->lastReadSize = fileSize;
    }

    const auto text = state->progressFile.loadFileAsString();
    double p = -1.0;
    juce::String detail, err;

    auto start = text.getCharPointer();
    auto cur = start;
    for (;;)
    {
        const bool end = cur.isEmpty();
        if (end || *cur == '\n')
        {
            const auto line = juce::String (start, cur).trimEnd();
            if (line.isNotEmpty())
            {
                const auto f = splitTabs (line);
                if (f.size() >= 2 && f[0] == "VM_PROGRESS")
                {
                    p = juce::jlimit (0.0, 1.0, static_cast<double> (f[1].getFloatValue()));
                    detail = f.size() > 2 ? f[2] : juce::String();
                }
                else if (f.size() >= 2 && f[0] == "VM_ERROR" && err.isEmpty())
                {
                    err = f.size() > 2 ? f[2] : f[1];
                }
            }
            if (end) break;
            ++cur;
            start = cur;
        }
        else
        {
            ++cur;
        }
    }

    if (p >= 0.0)
    {
        const auto prev = state->progress.exchange (p);
        std::lock_guard<std::mutex> l (state->lock);
        state->detail = detail.toStdString();
        if (std::abs (p - prev) > 1e-6)
            state->samples.emplace_back ((juce::Time::getMillisecondCounterHiRes() - state->startedMs) / 1000.0, p);
    }

    if (err.isNotEmpty())
    {
        std::lock_guard<std::mutex> l (state->lock);
        if (state->error.empty()) state->error = err.toStdString();
    }
}

void MainComponent::requestTaskCancel (const std::shared_ptr<AsrState>& state)
{
    if (state == nullptr) return;
    state->cancelRequested.store (true);
    // 脚本那边（crispasr_common.run_stream 的看门狗）看到这个文件就杀掉 crispasr 并按 143 退出
    juce::File (state->progressFile.getFullPathName() + ".cancel").replaceWithText ("cancel");
}
void MainComponent::writeAsrProgressTrace (const std::shared_ptr<AsrState>& state, bool ok,
                                           bool cancelled, const juce::File& out)
{
    juce::Array<juce::var> arr;
    double prev = -1.0;
    bool monotonic = true;
    {
        std::lock_guard<std::mutex> l (state->lock);
        for (const auto& s : state->samples)
        {
            if (s.second + 1e-9 < prev) monotonic = false;
            prev = s.second;
            juce::DynamicObject::Ptr e = new juce::DynamicObject();
            e->setProperty ("t", juce::String (s.first, 2));
            e->setProperty ("p", juce::String (s.second, 4));
            arr.add (juce::var (e.get()));
        }
    }
    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty ("steps", arr.size());
    root->setProperty ("lastProgress", prev);
    root->setProperty ("cancelled", cancelled);
    root->setProperty ("monotonic", monotonic);
    root->setProperty ("samples", juce::var (arr));
    // 判据：至少 4 次推进、一路不回头、最后到 100%（证明进度条真的会走，而不是一开始就画满）
    root->setProperty ("gate", (! cancelled && ok && arr.size() >= 4 && prev > 0.99 && monotonic) ? "pass" : "fail");
    out.replaceWithText (juce::JSON::toString (juce::var (root.get()), true));
}

void MainComponent::runWordScript (const juce::File& script,
                                   const juce::File& outJson,
                                   const juce::StringArray& extraArgs)
{
    if (busy.load()) return;

    if (!currentAudioFile.existsAsFile())
    {
        setStatus (juce::String::fromUTF8("请先导入音频"));
        return;
    }
    if (!script.existsAsFile())
    {
        setStatus (juce::String::fromUTF8("找不到脚本：") + script.getFullPathName());
        return;
    }

    outJson.deleteFile();

    // wordThread 全类只有一份。busy 本该挡住重入，但这里再兜一道：覆盖一个仍然
    // joinable 的 std::thread 会直接 std::terminate（导出对话框与识别抢同一份时
    // 就可能走到这里）。
    if (wordThread != nullptr)
    {
        if (wordThread->joinable()) wordThread->join();
        wordThread.reset();
    }

    setBusy (true);
    setStatus (juce::String::fromUTF8("正在识别词…"));

    // 进度遮罩：点下「识别」就出现；后台线程轮询进度文件，UI 线程只读内存
    auto state = std::make_shared<AsrState>();
    state->startedMs    = juce::Time::getMillisecondCounterHiRes();
    state->progressFile = juce::File::getSpecialLocation (juce::File::tempDirectory)
                            .getChildFile ("vm_asr_" + juce::String::toHexString (juce::Random::getSystemRandom().nextInt()) + ".progress");
    state->progressFile.deleteFile();
    juce::File (state->progressFile.getFullPathName() + ".cancel").deleteFile();
    asrState = state;
    showTaskOverlay (juce::String::fromUTF8 ("正在识别词…"), state);

    const auto wavPath = currentAudioFile.getFullPathName();
    const auto outPath = outJson.getFullPathName();
    const auto tracePath = asrTracePath;

    wordThread = std::make_unique<std::thread> ([this, script, outJson, wavPath, outPath, extraArgs, state, tracePath]
    {
        bool ok = false;
        bool cancelled = false;
        juce::String err;
        try
        {
            juce::ChildProcess proc;
            juce::StringArray args;
            args.add (getPythonExe());
            args.add (script.getFullPathName());
            args.add ("--wav");
            args.add (wavPath);
            args.add ("--out");
            args.add (outPath);
            args.add ("--progress-file");
            args.add (state->progressFile.getFullPathName());
            for (const auto& a : extraArgs) args.add (a);

            // 传 streamFlags = 0：不建 stdout/stderr 匿名管道，彻底消除 Windows 4KB 管道缓冲
            // 写满死锁（进度与错误全部走 --progress-file 文件通道）。
            if (proc.start (args, 0))
            {
                // 取消：先请脚本自己收手（由它杀 crispasr，不留孤儿进程），5 秒不返回才强杀。
                double killAfterMs = 0.0;
                while (! proc.waitForProcessToFinish (200))
                {
                    readProgressInto (state);
                    if (state->cancelRequested.load())
                    {
                        const double nowMs = juce::Time::getMillisecondCounterHiRes();
                        if (killAfterMs <= 0.0)       killAfterMs = nowMs + 5000.0;
                        else if (nowMs > killAfterMs) { proc.kill(); break; }
                    }
                }

                const auto rc = static_cast<int> (proc.getExitCode());
                cancelled = state->cancelRequested.load() || rc == 143;

                // 进程已退出：立刻补读一次进度文件，确保捕获脚本临终写下的 VM_ERROR
                // （不能指望 30Hz UI 轮询已经赶在退出前读到）。
                readProgressInto (state);
                {
                    std::lock_guard<std::mutex> l (state->lock);
                    if (! state->error.empty())
                        err = juce::String::fromUTF8 (state->error.c_str());   // 脚本自己说清为什么失败
                }
                ok = (! cancelled && rc == 0 && outJson.existsAsFile());
                if (! ok && err.isEmpty())
                    err = cancelled ? juce::String::fromUTF8 ("已取消")
                                    : juce::String::fromUTF8 ("脚本没写出结果（退出码 ")
                                          + juce::String (rc)
                                          + juce::String::fromUTF8 ("），请检查 CrispASR 是否随程序一同放在同级目录");
            }
            else
            {
                err = juce::String::fromUTF8 ("启动 Python 失败，请检查同级 python\\python.exe 或系统 Python");
            }
        }
        catch (...)
        {
            err = juce::String::fromUTF8("识别线程发生异常");
        }

        state->finished.store (true);

        // 这条消息可能晚于 MainComponent 析构才跑到（自检里 quitSoon 与识别收尾
        // 前后脚发生），所以必须用 SafePointer，不能捕获裸 this。
        juce::Component::SafePointer<MainComponent> safeThis (this);
        juce::MessageManager::callAsync ([safeThis, ok, err, outJson, cancelled, state, tracePath]
        {
            if (safeThis == nullptr)
            {
                state->progressFile.deleteFile();
                juce::File (state->progressFile.getFullPathName() + ".cancel").deleteFile();
                return;   // 已析构：顺手清理临时文件
            }

            // 关遮罩前再读一次：脚本最后写的 0.97 / 1.00 往往还没被 30Hz 的轮询赶上
            safeThis->readProgressInto (state);

            safeThis->setBusy (false);
            safeThis->closeTaskOverlay();
            state->progressFile.deleteFile();
            juce::File (state->progressFile.getFullPathName() + ".cancel").deleteFile();

            if (tracePath.isNotEmpty())
                safeThis->writeAsrProgressTrace (state, ok, cancelled, juce::File (tracePath));

            juce::String finalErr = err;
            {
                std::lock_guard<std::mutex> l (state->lock);
                if (! state->error.empty())
                    finalErr = juce::String::fromUTF8 (state->error.c_str());
            }

            if (cancelled)
            {
                safeThis->setStatus (juce::String::fromUTF8("已取消识别"));
            }
            else if (ok)
            {
                if (safeThis->loadWordsFromJson (outJson))
                    safeThis->setStatus (juce::String::fromUTF8("识别完成，共 ")
                                         + juce::String (safeThis->words.size())
                                         + juce::String::fromUTF8(" 词 — 点选或拖选后加载插件"));
                else
                    safeThis->setStatus (juce::String::fromUTF8("识别结果格式异常，未能加载词表"));
            }
            else
            {
                safeThis->setStatus (juce::String::fromUTF8("识别失败：") + finalErr);
            }

            if (safeThis->wordThread != nullptr && safeThis->wordThread->joinable())
                safeThis->wordThread->join();
            safeThis->wordThread.reset();
        });
    });
}

bool MainComponent::loadWordsFromJson (const juce::File& jsonFile)
{
    auto parsed = juce::JSON::parse (jsonFile);
    if (!parsed.isObject()) return false;

    auto* obj = parsed.getDynamicObject();
    if (obj == nullptr) return false;
    auto arr = obj->getProperty ("words").getArray();
    if (arr == nullptr) return false;

    words.clear();
    invalidateSearchIndex();   // 新词表替换旧词表，旧的命中位置作废
    for (const auto& item : *arr)
    {
        if (!item.isObject()) continue;
        auto* w = item.getDynamicObject();
        Word word;
        word.text  = w->getProperty ("word").toString();
        word.start = (double) w->getProperty ("start");
        word.end   = (double) w->getProperty ("end");
        words.push_back (word);
    }
    // 识别全文（带标点）：分句以它的句读点为准
    transcriptText = obj->getProperty ("text").toString();
    rebuildPhrases();

    stopPlayback();
    moments.clear();
    loopingMoment = -1;
    selFirst = selLast = -1;
    caretWord = -1;            // 词表已替换，旧光标下标必须清零以防 paint() 越界读
    preciseSelection = false;
    selStart = selEnd = 0.0;
    invalidateChainLink();
    for (auto& s : current.slots) releaseSlot (s, true);
    current = Moment {};
    syncGainPanControls();
    refreshSlotButtons();
    refreshTranscript();
    wordViewport.setViewPosition (0, 0);
    repaint();
    return true;
}

void MainComponent::runASR()
{
#ifdef VM_CPU_ONLY
    // 纯 CPU 版：固定 CPU + SenseVoice-Small，不用查显存。
    runASRWith (true, asrHotwords);
    return;
#else
    // 纯 GPU 版：固定 GPU。便携 GPU 包不随带 CPU 引擎与 CPU 模型，显存不足时不能再回退
    // 到 CPU（那条路必然失败）。先验显存，不够就直接说明，并指向纯 CPU 版。
    const auto hw = probeAsrHardware();
    if (! gpuMeetsAsrRequirements (hw))
    {
        setStatus (juce::String::fromUTF8 (
            "GPU 需要显存大于 6G 的 NVIDIA 显卡；当前机器不满足。请改用纯 CPU 版。"));
        return;
    }

    runASRWith (false, asrHotwords);
#endif
}

void MainComponent::runASRWith (bool cpu, const juce::String& context)
{
    if (busy.load()) return;
    juce::StringArray args;
#ifdef VM_CPU_ONLY
    cpu = true;   // CPU-only 版：固定走纯 CPU + SenseVoice-Small
    args.add ("--engine");
    args.add ("sensevoice");
#endif
    if (cpu) args.add ("--cpu");
    const auto trimmedCtx = context.trim().trimCharactersAtEnd ("\\");
    if (trimmedCtx.isNotEmpty())
        args.add ("--context=" + trimmedCtx);   // 等号形式避免以 '-' 开头被 argparse 误当参数
    runWordScript (getScript ("asr_transcript.py"),
                   currentAudioFile.getSiblingFile (currentAudioFile.getFileNameWithoutExtension() + "_words_asr.json"),
                   args);
}

void MainComponent::updateAsrModeLabel()
{
    asrModeLabel.setText (asrUseCpu ? juce::String::fromUTF8("CPU")
                                    : juce::String::fromUTF8("GPU"),
                          juce::dontSendNotification);
}

void MainComponent::fillAsrMenu (juce::PopupMenu& menu)
{
    // 两项：GPU / CPU，**永远都能点**。
    // 旧版硬件不够就把 GPU 置灰，灰掉的项点不动，用户只当程序坏了（见 8r 原方案，已否）。
    themeMenu (menu);
    menu.addItem (1, "GPU", true, ! asrUseCpu);
    menu.addItem (2, "CPU", true, asrUseCpu);
}

void MainComponent::chooseAsrMode (int itemId)
{
#ifdef VM_CPU_ONLY
    juce::ignoreUnused (itemId);
    asrUseCpu = true;
    updateAsrModeLabel();
    return;
#else
    if (itemId != 1 && itemId != 2) return;

    // 硬件不够还选 GPU：不切档，弹「GPU 显存不足」把情况说清楚（确认了才落到 CPU 档）。
    // 这里是在挑档位、不是在下达识别指令，所以**不顺手开跑识别** —— 那是左键「识别」那条路。
    if (itemId == 1 && ! gpuMeetsAsrRequirements (probeAsrHardware()))
    {
        confirmAsrCpuFallback (false);
        return;
    }

    asrUseCpu = (itemId == 2);
    if (! selfTestRun) saveAsrSettings();
    updateAsrModeLabel();
#endif
}

void MainComponent::asrMenu()
{
    // 菜单只有两项，内容与「点了之后怎么落地」分开：落地走 chooseAsrMode，
    // 那条判断（硬件不够选 GPU → 弹框）能被 --test-asrmenu 直接调用验证
    // （OS 级点击在 WorkBuddy 抢焦点的环境下不可信，弹层截图也拍不到菜单项）。
    juce::PopupMenu menu;
    fillAsrMenu (menu);

    juce::Component::SafePointer<MainComponent> safeThis (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&asrButton),
        [safeThis] (int r)
        {
            if (safeThis != nullptr) safeThis->chooseAsrMode (r);
        });
}

void MainComponent::pluginMenu()
{
    // 原菜单栏「插件」项的等价入口；「处理」菜单暂不提供。
    juce::PopupMenu menu;
    themeMenu (menu);
    menu.addSectionHeader (juce::String::fromUTF8 ("插件"));
    menu.addItem (1, juce::String::fromUTF8 ("扫描新增插件..."),
                  ! pluginsScanning.load());
    menu.addItem (2, juce::String::fromUTF8 ("全部重新扫描..."),
                  ! pluginsScanning.load());
    menu.addSeparator();
    menu.addItem (3, juce::String::fromUTF8 ("添加扫描文件夹..."));
    menu.addItem (4, juce::String::fromUTF8 ("恢复默认扫描路径"));
    menu.addItem (5, juce::String::fromUTF8 ("查看扫描路径"));

    juce::Component::SafePointer<MainComponent> safeThis (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&pluginsButton),
        [safeThis] (int r)
        {
            if (safeThis == nullptr || r <= 0) return;
            switch (r)
            {
                case 1: safeThis->scanPlugins (false);       break;
                case 2: safeThis->scanPlugins (true);        break;
                case 3: safeThis->addScanFolder();           break;
                case 4: safeThis->resetScanPaths();          break;
                case 5: safeThis->showScanPaths();           break;
                default: break;
            }
        });
}

//==============================================================================
// 「声卡设置」窗口：装 JUCE 现成的 AudioDeviceSelectorComponent，但外观和主界面拉齐——
// 不用原生标题栏，改用主窗同款 36px 自绘深色条（可拖动 + 细线关闭键）；控件按 Theme
// 配色刷色。标签/按钮的中文是构造后手动替换的：JUCE 9 的 LocalisedStrings 解析器对
// 多字节译文有毛病（UTF-8 串成 Latin-1 乱码），而且 TRANS() 在选择器构造时求值、
// 换设备类型还会重建内部控件——手动遍历替换反而确定，重建后补挂即可。
// 设备类型下拉里出现 ASIO 依赖编译期 JUCE_ASIO=1（JUCE 9 自带 Steinberg SDK 头文件）。

// 选择器控件的主题化：字体与主界面一致（雅黑），下拉框/勾选框刷成 Theme 暖棕系。
// 注意：JUCE 内部控件（按钮/列表/开关）画色用单参 findColour，只回落到 L&F、不沿父链
// 找窗口 setColour——所以 Theme 色必须刷在 L&F 上（本类只服务这个窗口，不外溢）。
class DeviceLookAndFeel : public GlowButtonLookAndFeel
{
public:
    DeviceLookAndFeel()
    {
        setColour (juce::TextButton::buttonColourId,   Theme::surface);
        setColour (juce::TextButton::textColourOffId,  Theme::textPrimary);
        setColour (juce::TextButton::textColourOnId,   juce::Colours::white);
        setColour (juce::Label::textColourId,          Theme::textPrimary);
        setColour (juce::ListBox::backgroundColourId,  Theme::surface);
        setColour (juce::ListBox::outlineColourId,     Theme::hairline);
        setColour (juce::ToggleButton::textColourId,   Theme::textPrimary);
        setColour (juce::ToggleButton::tickColourId,   Theme::amber);
    }
    juce::Font getTextButtonFont (juce::TextButton&, int) override { return vmUiFont (14.0f); }
    juce::Font getLabelFont (juce::Label&) override                { return vmUiFont (13.0f); }
    juce::Font getComboBoxFont (juce::ComboBox&) override          { return vmUiFont (13.0f); }

    void drawComboBox (juce::Graphics& g, int width, int height, bool isButtonDown,
                       int buttonX, int buttonY, int buttonW, int buttonH,
                       juce::ComboBox&) override
    {
        auto r = juce::Rectangle<float> (0.5f, 0.5f, (float) width - 1.0f, (float) height - 1.0f);
        const float rad = juce::jmin (5.0f, r.getHeight() * 0.30f);
        g.setColour (isButtonDown ? Theme::elevated : Theme::surface);
        g.fillRoundedRectangle (r, rad);
        g.setColour (isButtonDown ? Theme::amber : Theme::strongBorder);
        g.drawRoundedRectangle (r, rad, 1.0f);

        const float cx = (float) buttonX + (float) buttonW * 0.5f;
        const float cy = (float) buttonY + (float) buttonH * 0.5f + 1.0f;
        const float s = 4.0f;
        juce::Path arrow;
        arrow.startNewSubPath (cx - s, cy - s * 0.6f);
        arrow.lineTo (cx, cy + s * 0.6f);
        arrow.lineTo (cx + s, cy - s * 0.6f);
        g.setColour (Theme::textSecondary);
        g.strokePath (arrow, juce::PathStrokeType (1.4f));
    }

    void drawTickBox (juce::Graphics& g, juce::Component&,
                      float x, float y, float w, float h,
                      bool ticked, bool isEnabled, bool, bool) override
    {
        auto r = juce::Rectangle<float> (x, y, w, h).reduced (0.5f);
        g.setColour (ticked ? Theme::amber : (isEnabled ? Theme::canvas : Theme::hairline));
        g.fillRoundedRectangle (r, 3.0f);
        g.setColour (ticked ? Theme::amber : Theme::strongBorder);
        g.drawRoundedRectangle (r, 3.0f, 1.0f);
        if (ticked)
        {
            g.setColour (Theme::canvas);
            g.drawLine (x + w * 0.24f, y + h * 0.55f, x + w * 0.42f, y + h * 0.73f, 1.6f);
            g.drawLine (x + w * 0.42f, y + h * 0.73f, x + w * 0.76f, y + h * 0.30f, 1.6f);
        }
    }
};

// 36px 自绘标题条：与主窗同款——canvas 底、应用图标 + 标题、右上细线 ×（hover 橙）。
// 拖动方式也照主窗（不用 WM_NCLBUTTONDOWN，它会进系统模态拿不到 mouseMove）。
class DeviceTitleBar : public juce::Component
{
public:
    DeviceTitleBar (juce::Image iconIn, std::function<void()> onCloseIn)
      : appIcon (std::move (iconIn)), onClose (std::move (onCloseIn)) {}

    void paint (juce::Graphics& g) override
    {
        g.fillAll (Theme::canvas);
        if (appIcon.isValid())
        {
            const int s = 18;
            g.drawImage (appIcon, 12, (getHeight() - s) / 2, s, s,
                         0, 0, appIcon.getWidth(), appIcon.getHeight());
        }
        g.setColour (Theme::textPrimary);
        g.setFont (vmUiFont (13.0f));
        g.drawText (juce::String::fromUTF8 ("声卡设置"), 38, 0, getWidth() - 110, getHeight(),
                    juce::Justification::centredLeft, false);

        auto r = closeRect.toFloat();
        if (hoverClose)
        {
            g.setColour (juce::Colour (0x22ffffff));
            g.fillRoundedRectangle (r.reduced (5.0f), 4.0f);
        }
        g.setColour (hoverClose ? Theme::hoverGlow : Theme::textPrimary);
        const float cx = r.getCentreX(), cy = r.getCentreY();
        g.drawLine (cx - 6.0f, cy - 6.0f, cx + 6.0f, cy + 6.0f, 1.3f);
        g.drawLine (cx + 6.0f, cy - 6.0f, cx - 6.0f, cy + 6.0f, 1.3f);
    }

    void resized() override { closeRect = { getWidth() - 40, 0, 40, getHeight() }; }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const bool h = closeRect.contains (e.getPosition());
        if (h != hoverClose) { hoverClose = h; repaint(); }
    }
    void mouseExit (const juce::MouseEvent&) override { hoverClose = false; repaint(); }
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (closeRect.contains (e.getPosition())) { pressedClose = true; return; }
        dragging = true;
        dragStartScreen = e.getScreenPosition();
        dragStartWindow = getTopLevelComponent()->getScreenPosition();
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! dragging) return;
        const auto delta = e.getScreenPosition() - dragStartScreen;
        auto* top = getTopLevelComponent();
        top->setBounds (dragStartWindow.getX() + delta.getX(),
                        dragStartWindow.getY() + delta.getY(),
                        top->getWidth(), top->getHeight());
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (pressedClose && closeRect.contains (e.getPosition()) && onClose) onClose();
        pressedClose = false;
        dragging = false;
    }

private:
    juce::Image appIcon;
    std::function<void()> onClose;
    juce::Rectangle<int> closeRect;
    juce::Point<int> dragStartScreen;
    juce::Point<int> dragStartWindow;
    bool hoverClose = false, pressedClose = false, dragging = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DeviceTitleBar)
};

// 窗体：标题条 36 + 选择器占满其余
class DeviceWindowBody : public juce::Component
{
public:
    DeviceWindowBody (DeviceTitleBar& barIn, juce::AudioDeviceSelectorComponent& selIn)
      : bar (barIn), selector (selIn)
    {
        addAndMakeVisible (bar);
        addAndMakeVisible (selector);
    }
    void resized() override
    {
        auto a = getLocalBounds();
        bar.setBounds (a.removeFromTop (36));
        selector.setBounds (a);
    }
private:
    DeviceTitleBar& bar;
    juce::AudioDeviceSelectorComponent& selector;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DeviceWindowBody)
};

class DeviceSettingsWindow : public juce::DocumentWindow,
                             public juce::ComponentListener,
                             public juce::Timer
{
public:
    static constexpr int barHeight = 36;

    DeviceSettingsWindow (juce::AudioDeviceManager& dm, const juce::Image& icon)
      : DocumentWindow (juce::String::fromUTF8 ("声卡设置"),
                        Theme::canvas,
                        juce::DocumentWindow::closeButton),
        selector (dm, 0, 0, 0, 2, false, false, true, false),
        titleBar (icon, [this] { if (onClose) onClose(); })
    {
        deviceLookAndFeel.applyMenuColours();
        setLookAndFeel (&deviceLookAndFeel);

        // 与主窗同款：原生标题栏、系统按钮都不要，窗框圆角交给 Windows
        setUsingNativeTitleBar (false);
        setTitleBarHeight (0);
        setTitleBarButtonsRequired (0, false);
        setResizable (true, false);
        // 标题条/选择器是成员，~DeviceSettingsWindow 须显式先 clearContentComponent() 再销毁成员
        setContentOwned (new DeviceWindowBody (titleBar, selector), true);

        // 换设备类型会重建选择器内部控件（英文文本跟着复活），挂监听每次重建后补挂中文。
        // Test/控制面板/重置设备 在 deviceManager 回调里补建（孙子级变化监听收不全），
        // 再加 400ms 轻轮询兜底——整棵子树才二十来个组件，代价可忽略
        selector.addComponentListener (this);
        relabelControls();
        startTimer (400);
    }

    ~DeviceSettingsWindow() override
    {
        stopTimer();
        selector.removeComponentListener (this);
        setVisible (false);
        clearContentComponent();
        setLookAndFeel (nullptr);
    }

    void timerCallback() override
    {
        relabelControls();
    }

    // JUCE 9 没有 childAdded 回调；换设备类型会重建内部控件（英文文本复活），
    // 子件增减走 componentChildrenChanged——变了就补挂中文
    void componentChildrenChanged (juce::Component&) override { relabelControls(); }

    // 选择器在 resized() 里自我收缩到内容高，量一次收合窗高并钉成最小值
    void fitToSelector()
    {
        selector.setSize (selector.getWidth(), 10);
        const int h = juce::jmax (320, barHeight + selector.getHeight() + 12);
        setResizeLimits (430, h, 900, 1400);
        setSize (430, h);
    }

    void closeButtonPressed() override { if (onClose) onClose(); }

    std::function<void()> onClose;

private:
    // 把选择器子树里的英文 Label / TextButton 换成中文。只按整句英文精确匹配，
    // 设备/声道名（TOPPING、Playback 3 + 4 等）不在表内，原样保留。
    static void relabelTree (juce::Component& c)
    {
        static const std::pair<juce::String, juce::String> map[] =
        {
            { "Audio device type:", juce::String::fromUTF8 ("设备类型：") },
            { "Device:",            juce::String::fromUTF8 ("输出设备：") },
            { "Output:",            juce::String::fromUTF8 ("输出设备：") },
            { "Input:",             juce::String::fromUTF8 ("输入设备：") },
            { "Active output channels:", juce::String::fromUTF8 ("输出声道：") },
            { "Active input channels:",  juce::String::fromUTF8 ("输入声道：") },
            { "Sample rate:",       juce::String::fromUTF8 ("采样率：") },
            { "Audio buffer size:", juce::String::fromUTF8 ("缓冲区大小：") },
            { "<< none >>",         juce::String::fromUTF8 ("（无设备）") },
            { "(no audio output channels found)", juce::String::fromUTF8 ("（未找到输出声道）") },
            { "Test",               juce::String::fromUTF8 ("测试") },
            { "Control Panel",      juce::String::fromUTF8 ("控制面板") },
            { "Reset Device",       juce::String::fromUTF8 ("重置设备") },
        };
        if (auto* l = dynamic_cast<juce::Label*> (&c))
        {
            for (const auto& m : map)
                if (l->getText() == m.first) { l->setText (m.second, juce::NotificationType::dontSendNotification); break; }
        }
        else if (auto* b = dynamic_cast<juce::TextButton*> (&c))
        {
            // 两个分支都必须各自包大括号：少了花括号，else 按 dangling-else 规则会挂到
            // for 里的最内层 if，Label 转换失败时整个 for（连 else-if）被跳过，按钮永远轮不到
            for (const auto& m : map)
                if (b->getButtonText() == m.first) { b->setButtonText (m.second); break; }
        }
        else if (auto* cb = dynamic_cast<juce::ComboBox*> (&c))
        {
            // 下拉框的选项文本不是子组件，上面两条链都够不着，得单独换：
            // 缓冲区条目「N samples (X ms)」和占位项；设备名 / 驱动通道名原样保留
            // 坑：getItemText 用 0 起索引，changeItemText 却按 itemId 查找——得用 getItemId 换
            for (int i = 0; i < cb->getNumItems(); ++i)
            {
                const auto t = cb->getItemText (i);
                juce::String nt;
                if (t == "<< none >>")                            nt = juce::String::fromUTF8 ("（无设备）");
                else if (t == "(no audio output channels found)")  nt = juce::String::fromUTF8 ("（未找到输出声道）");
                else if (t.contains (" samples (") && t.endsWith (" ms)"))
                {
                    // "512 samples (10.7 ms)" → "512 样本 (10.7 毫秒)"
                    const auto num = t.upToFirstOccurrenceOf (" samples (", false, false);
                    const auto ms  = t.fromFirstOccurrenceOf (" samples (", false, false)
                                       .upToLastOccurrenceOf (" ms)", false, false);
                    nt = num + juce::String::fromUTF8 (" 样本 (") + ms + juce::String::fromUTF8 (" 毫秒)");
                }
                if (nt.isNotEmpty())
                {
                    // 「是否当前显示项」必须在改文本之前判断：getText 读的是内部 Label，
                    // 文本一改，getSelectedItemIndex 因 Label 与菜单项不符直接报 -1
                    const int id = cb->getItemId (i);
                    const bool showing = id != 0 && t == cb->getText();
                    cb->changeItemText (id, nt);
                    // 只有命中的正是当前显示项才重设选中刷新 Label；
                    // 对占位「无设备」这类未显示项重设会把选择真的切过去
                    if (showing)
                        cb->setSelectedId (id, juce::NotificationType::dontSendNotification);
                }
            }
        }
        for (auto* child : c.getChildren())
            if (child != nullptr) relabelTree (*child);
    }

    void relabelControls() { relabelTree (selector); }

    DeviceLookAndFeel deviceLookAndFeel;
    juce::AudioDeviceSelectorComponent selector;
    DeviceTitleBar titleBar;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DeviceSettingsWindow)
};

juce::File MainComponent::getDeviceSettingsFile()
{
    return getAppDataDir().getChildFile ("AudioDevice.xml");
}

void MainComponent::initAudioDevices()
{
    // 按上次选的声卡起（%APPDATA%\VoxMoments\AudioDevice.xml）。ASIO 驱动是独占的，
    // 可能被别的宿主占用；打不开（或设备已被拔掉）就切回非 ASIO 系统默认，别让程序没声。
    if (const auto xml = juce::XmlDocument::parse (getDeviceSettingsFile()); xml != nullptr)
    {
        const auto err = deviceManager.initialise (0, 2, xml.get(), true);
        if (err.isNotEmpty() || deviceManager.getCurrentAudioDevice() == nullptr)
        {
            deviceManager.closeAudioDevice();
            // 若当前停留在失效的 ASIO 类型上，先切到 Windows Audio / 首个非 ASIO 类型，
            // 否则 initialiseWithDefaultDevices 仍会重试同一只注册表里存在的坏 ASIO 驱动。
            if (deviceManager.getCurrentAudioDeviceType().equalsIgnoreCase ("ASIO"))
            {
                for (auto* t : deviceManager.getAvailableDeviceTypes())
                    if (t != nullptr && ! t->getTypeName().equalsIgnoreCase ("ASIO"))
                    {
                        deviceManager.setCurrentAudioDeviceType (t->getTypeName(), false);
                        break;
                    }
            }
            deviceManager.initialiseWithDefaultDevices (0, 2);
        }
        return;
    }
    deviceManager.initialiseWithDefaultDevices (0, 2);
}

void MainComponent::saveDeviceSettings()
{
    // 从没改过设置时 createStateXml 返回 null，此时保持不落盘（下次照旧走默认）
    const auto xml = deviceManager.createStateXml();
    if (xml == nullptr) return;
    getAppDataDir().createDirectory();
    getDeviceSettingsFile().replaceWithText (xml->toString());
}

void MainComponent::openDeviceSettings()
{
    if (deviceWindow != nullptr)
    {
        if (deviceWindow->isVisible())
        {
            deviceWindow->toFront (true);
            return;
        }
        deviceWindow.reset();
    }

    const auto appIcon = juce::ImageFileFormat::loadFrom (vmFindAppIconFile());

    auto win = std::make_unique<DeviceSettingsWindow> (deviceManager, appIcon);
    auto* rawWin = win.get();
    juce::Component::SafePointer<MainComponent> safeThis (this);
    win->onClose = [safeThis, rawWin]
    {
        if (safeThis == nullptr) return;
        if (! safeThis->selfTestRun)
            safeThis->saveDeviceSettings();
        if (safeThis->deviceWindow.get() == rawWin)
            safeThis->deviceWindow->setVisible (false);
        // 不能在窗口自己的关闭回调里销毁它（peer 重入），回拍再收；必须判空 safeThis 且核对指针防重开竞态
        juce::Timer::callAfterDelay (50, [safeThis, rawWin]
        {
            if (safeThis != nullptr && safeThis->deviceWindow.get() == rawWin)
                safeThis->deviceWindow.reset();
        });
    };
    win->setSize (430, 620);   // 先给足高度让选择器完整布局，再按内容收合
    win->setVisible (true);
    win->fitToSelector();
    win->centreWithSize (430, win->getHeight());

#if JUCE_WINDOWS
    if (auto* peer = win->getPeer())
    {
        if (appIcon.isValid()) peer->setIcon (appIcon);
        auto* hwnd = reinterpret_cast<HWND> (peer->getNativeHandle());
        if (hwnd != nullptr)
        {
            BOOL dark = TRUE;
            ::DwmSetWindowAttribute (hwnd, 20, &dark, sizeof (dark));   // 暗色标题/边框
            ::DwmSetWindowAttribute (hwnd, 19, &dark, sizeof (dark));
            int round = 2;
            ::DwmSetWindowAttribute (hwnd, 33, &round, sizeof (round)); // Win11 圆角
        }
    }
#endif
    deviceWindow = std::move (win);

    setStatus (juce::String::fromUTF8 ("声卡设置 —— 设备类型选 ASIO 可列出系统注册的 ASIO 驱动；改完即生效"));
}

void MainComponent::loadAsrSettings()
{
    const auto f = getAppDataDir().getChildFile ("AsrSettings.txt");
    if (! f.existsAsFile()) return;
    for (const auto& line : juce::StringArray::fromLines (f.loadFileAsString()))
    {
#ifdef VM_CPU_ONLY
        // CPU-only 版不读档位：与 GPU 版共用 AppData 时不被串改成 GPU
        if (line.startsWith ("hotwords="))  asrHotwords = line.fromFirstOccurrenceOf ("=", false, false);
#else
        if (line.startsWith ("cpu="))       asrUseCpu = line.fromFirstOccurrenceOf ("=", false, false) == "1";
        if (line.startsWith ("hotwords="))  asrHotwords = line.fromFirstOccurrenceOf ("=", false, false);
#endif
    }
}

void MainComponent::saveAsrSettings() const
{
    const auto dir = getAppDataDir();
    dir.createDirectory();
    const auto f = dir.getChildFile ("AsrSettings.txt");
    juce::StringArray lines;
#ifdef VM_CPU_ONLY
    // CPU-only 版与 GPU 版共用 AppData 时保留已有的 cpu= 项，避免顺手抹掉 GPU 版档位设置
    if (f.existsAsFile())
        for (const auto& l : juce::StringArray::fromLines (f.loadFileAsString()))
            if (l.startsWith ("cpu=")) { lines.add (l); break; }
#else
    lines.add (juce::String ("cpu=") + (asrUseCpu ? "1" : "0"));
#endif
    lines.add ("hotwords=" + asrHotwords);
    f.replaceWithText (lines.joinIntoString ("\n"));
}

// 导出预检：空串 = 可以导；否则是原因。GUI「导出」与 MCP export 共用同一套门槛。
juce::String MainComponent::exportPrecheck()
{
    if (!audioBuffer || sampleRate <= 0.0)
        return juce::String::fromUTF8("请先导入音频");
    if (moments.empty())
        return juce::String::fromUTF8("还没有已应用的选区效果链，请先选词、加载插件并应用");
    if (busy.load())
        return juce::String::fromUTF8("应用正忙（识别/对齐/导出进行中）");
    if (pluginsScanning.load())
        return juce::String::fromUTF8("插件正在扫描，请等扫描完成（或取消）后再渲染导出");
    return {};
}

// 起渲染线程。调用前必须已 setBusy(true) 且预检通过——wordThread 是全局唯一一份，
// busy 置位与线程启动之间不许再让别的任务（识别等）抢占它，否则覆盖 joinable 线程。
void MainComponent::startExportThread (const juce::File& out)
{
    stopPlayback();   // 防止回放与离线渲染争用退休池实例

    setStatus (juce::String::fromUTF8 ("正在离线渲染 ")
               + juce::String (moments.size())
               + juce::String::fromUTF8 (" 个选区，请稍候…"));

    if (wordThread != nullptr)
    {
        if (wordThread->joinable()) wordThread->join();
        wordThread.reset();
    }
    for (auto& inst : exportOwnedInstances)
        if (inst != nullptr) { inst->releaseResources(); inst->setNonRealtime (false); }
    retireInstances (std::move (exportOwnedInstances));
    exportOwnedInstances.clear();

    // 在消息线程预建/复用并准备所有 VST3 实例（JUCE 9 VST3 的 prepareToPlay /
    // setStateInformation / 析构均要求消息线程，禁止在后台线程调用否则关窗必死锁）。
    auto sorted = moments;
    std::sort (sorted.begin(), sorted.end(),
               [] (const BakedMoment& a, const BakedMoment& b) { return a.start < b.start; });

    constexpr int blockSize = 512;
    std::vector<PreparedExportMoment> prepared;
    juce::StringArray skippedPlugins;

    for (const auto& m : sorted)
    {
        if (! m.applied || ! std::isfinite (m.start) || ! std::isfinite (m.end) || m.end <= m.start)
            continue;

        PreparedExportMoment pm;
        pm.moment = m;
        pm.procChannels = 2;
        pm.totalLatency = 0;

        for (const auto& slot : m.slots)
        {
            if (! slotRenders (slot)) continue;
            auto desc = knownPluginList.getTypeForIdentifierString (slot.identifier);
            if (desc == nullptr)
            {
                skippedPlugins.addIfNotAlreadyThere (slot.name.isEmpty() ? slot.identifier : slot.name);
                continue;
            }

            juce::String error;
            auto inst = acquirePluginInstance (*desc, sampleRate, blockSize, error);
            if (inst == nullptr)
            {
                skippedPlugins.addIfNotAlreadyThere (desc->name);
                continue;
            }

            inst->enableAllBuses();
            inst->setPlayConfigDetails (2, 2, sampleRate, blockSize);
            inst->setNonRealtime (true);
            inst->prepareToPlay (sampleRate, blockSize);
            if (slot.state.getSize() > 0)
                inst->setStateInformation (slot.state.getData(), (int) slot.state.getSize());

            pm.procChannels = juce::jmax (pm.procChannels,
                                          inst->getTotalNumInputChannels(),
                                          inst->getTotalNumOutputChannels());
            pm.totalLatency += juce::jmax (0, inst->getLatencySamples());
            pm.chain.push_back (inst.get());
            exportOwnedInstances.push_back (std::move (inst));
        }

        const float mGain = juce::Decibels::decibelsToGain (m.gainDb, -96.0f);
        const float mPan  = juce::jlimit (-1.0f, 1.0f, m.pan);
        const bool hasGainPan = (mGain != 1.0f) || (mPan != 0.0f);
        if (! pm.chain.empty() || hasGainPan)
            prepared.push_back (std::move (pm));
    }

    auto cancelFlag = std::make_shared<std::atomic<bool>> (false);
    exportCancel = cancelFlag;

    // 线程体里只做纯 DSP (processBlock) 与 WAV 写盘，绝不触碰消息线程锁：
    // ~MainComponent 置 cancelFlag=true 后 join 毫秒级返回，再由消息线程归还实例。
    wordThread = std::make_unique<std::thread> ([this, out, prepared = std::move (prepared), cancelFlag, skippedPlugins]
    {
        bool ok = false;
        bool cancelled = false;
        juce::String err;
        try
        {
            renderAndWrite (out, prepared, cancelFlag.get());
            cancelled = cancelFlag->load();
            ok = ! cancelled;
        }
        catch (const std::exception& e)
        {
            err = juce::String::fromUTF8 (e.what());
        }
        catch (...)
        {
            err = juce::String::fromUTF8 ("渲染过程发生异常");
        }

        // 收尾消息可能晚于 MainComponent 析构才跑到，必须 SafePointer。
        juce::Component::SafePointer<MainComponent> safeSelf (this);
        juce::MessageManager::callAsync ([safeSelf, ok, cancelled, err, out, skippedPlugins]
        {
            if (safeSelf == nullptr) return;

            if (safeSelf->wordThread != nullptr && safeSelf->wordThread->joinable())
                safeSelf->wordThread->join();
            safeSelf->wordThread.reset();

            for (auto& inst : safeSelf->exportOwnedInstances)
                if (inst != nullptr) { inst->releaseResources(); inst->setNonRealtime (false); }
            safeSelf->retireInstances (std::move (safeSelf->exportOwnedInstances));
            safeSelf->exportOwnedInstances.clear();
            safeSelf->exportCancel.reset();

            safeSelf->setBusy (false);
            if (cancelled)
                safeSelf->setStatus (juce::String::fromUTF8 ("已取消导出"));
            else if (ok)
            {
                juce::String msg = juce::String::fromUTF8 ("已导出：") + out.getFullPathName();
                if (! skippedPlugins.isEmpty())
                    msg += juce::String::fromUTF8 ("（以下插件未加载已跳过：")
                         + skippedPlugins.joinIntoString ("、") + juce::String::fromUTF8 ("）");
                safeSelf->setStatus (msg);
            }
            else
                safeSelf->setStatus (juce::String::fromUTF8 ("导出失败：") + err);
        });
    });
}

void MainComponent::exportAudio()
{
    const auto pre = exportPrecheck();
    if (pre.isNotEmpty())
    {
        setStatus (pre);
        return;
    }

    exportChooser = std::make_unique<juce::FileChooser> (
        juce::String::fromUTF8("导出处理后 WAV"),
        currentAudioFile.getSiblingFile (currentAudioFile.getFileNameWithoutExtension() + "_vox.wav"),
        "*.wav");

    // busy 在弹出保存框之前就要置位。以前是等用户确认路径后才置位，中间这段空档
    // 还能点「识别」：识别线程先占走唯一那份 wordThread，回头再开渲染线程就等于
    // 覆盖一个 joinable 的 std::thread → std::terminate。
    setBusy (true);

    juce::Component::SafePointer<MainComponent> safeThis (this);
    exportChooser->launchAsync (
        juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
            | juce::FileBrowserComponent::warnAboutOverwriting,
        [safeThis] (const juce::FileChooser& fc)
        {
            if (safeThis == nullptr) return;

            auto out = fc.getResult();
            safeThis->exportChooser.reset();
            if (out == juce::File {})
            {
                safeThis->setBusy (false);   // 取消也要解锁，否则整个界面卡在 busy 里
                return;
            }
            if (! out.hasFileExtension ("wav"))
                out = juce::File (out.getFullPathName() + ".wav");

            safeThis->startExportThread (out);
        });
}

// 「导出」右键菜单：导出 Cubase 14+ .dawproject MIDI 文字导航轨（按句切块，不切分原音频）。
void MainComponent::exportMenu()
{
    if (busy.load()) return;

    juce::PopupMenu menu;
    themeMenu (menu);
    menu.addItem (1, juce::String::fromUTF8 ("导出 Cubase 导航轨 (.dawproject)…"));

    juce::Component::SafePointer<MainComponent> safeThis (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&exportButton),
        [safeThis] (int r)
        {
            if (safeThis == nullptr || r != 1) return;
            safeThis->exportCubaseNav();
        });
}

void MainComponent::exportCubaseNav()
{
    if (busy.load()) return;
    if (words.empty())
    {
        setStatus (juce::String::fromUTF8 ("请先导入音频并完成识别，再导出 Cubase 导航轨"));
        return;
    }

    auto* aw = new juce::AlertWindow (
        juce::String::fromUTF8 ("导出 Cubase 导航轨"),
        juce::String::fromUTF8 ("输入目标 Cubase 工程的 BPM（按句生成 MIDI 导航块，不带标点；\n导入 Cubase 提示「创建新工程」时点「否」即可追加到当前工程）："),
        juce::MessageBoxIconType::NoIcon,
        this);

    const juce::String defaultBpm = (std::abs (lastCubaseBpm - std::round (lastCubaseBpm)) < 1.0e-4)
                                  ? juce::String ((int) std::round (lastCubaseBpm))
                                  : juce::String (lastCubaseBpm, 2);
    aw->addTextEditor ("bpm", defaultBpm, juce::String::fromUTF8 ("工程 BPM："));
    aw->addButton (juce::String::fromUTF8 ("下一步"), 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton (juce::String::fromUTF8 ("取消"),   0, juce::KeyPress (juce::KeyPress::escapeKey));
    vmStyleAlertWindow (*aw);

    if (auto* te = aw->getTextEditor ("bpm"))
    {
        te->setInputRestrictions (10, "0123456789.");
        te->selectAll();
    }

    juce::Component::SafePointer<MainComponent> safeThis (this);
    aw->enterModalState (true, juce::ModalCallbackFunction::create (
        [safeThis, aw] (int result)
        {
            if (result != 1 || safeThis == nullptr) return;

            const double bpm = aw->getTextEditorContents ("bpm").trim().getDoubleValue();
            if (! std::isfinite (bpm) || bpm < 20.0 || bpm > 666.0)
            {
                safeThis->setStatus (juce::String::fromUTF8 ("BPM 须在 20 ～ 666 之间"));
                return;
            }
            safeThis->lastCubaseBpm = bpm;

            const auto defaultFile = safeThis->currentAudioFile.existsAsFile()
                ? safeThis->currentAudioFile.getSiblingFile (
                      safeThis->currentAudioFile.getFileNameWithoutExtension() + "_cubase_nav.dawproject")
                : juce::File::getSpecialLocation (juce::File::userDesktopDirectory)
                      .getChildFile ("voxmoments_cubase_nav.dawproject");

            safeThis->exportChooser = std::make_unique<juce::FileChooser> (
                juce::String::fromUTF8 ("导出 Cubase 导航轨 (.dawproject)"),
                defaultFile,
                "*.dawproject");
            safeThis->exportChooser->launchAsync (
                juce::FileBrowserComponent::saveMode
                    | juce::FileBrowserComponent::canSelectFiles
                    | juce::FileBrowserComponent::warnAboutOverwriting,
                [safeThis, bpm] (const juce::FileChooser& fc)
                {
                    if (safeThis == nullptr) return;
                    auto out = fc.getResult();
                    safeThis->exportChooser.reset();
                    if (out == juce::File {}) return;
                    if (! out.hasFileExtension ("dawproject"))
                        out = juce::File (out.getFullPathName() + ".dawproject");

                    juce::String err;
                    const int count = safeThis->writeCubaseDawproject (out, bpm, err);
                    if (count > 0)
                    {
                        const juce::String bpmStr = (std::abs (bpm - std::round (bpm)) < 1.0e-4)
                                                  ? juce::String ((int) std::round (bpm))
                                                  : juce::String (bpm, 2);
                        safeThis->setStatus (juce::String::fromUTF8 ("已导出 Cubase 导航轨（")
                            + juce::String (count)
                            + juce::String::fromUTF8 (" 句，BPM=")
                            + bpmStr
                            + juce::String::fromUTF8 ("）：")
                            + out.getFullPathName());
                    }
                    else
                    {
                        safeThis->setStatus (juce::String::fromUTF8 ("导出 Cubase 导航轨失败：") + err);
                    }
                });
        }), true);
    aw->setVisible (true);
}

int MainComponent::writeCubaseDawproject (const juce::File& outFile, double bpm, juce::String& error) const
{
    if (words.empty())
    {
        error = juce::String::fromUTF8 ("词表为空");
        return 0;
    }
    if (! std::isfinite (bpm) || bpm < 20.0 || bpm > 666.0)
    {
        error = juce::String::fromUTF8 ("BPM 无效");
        return 0;
    }

    const juce::String sentBreakChars = juce::String::fromUTF8 ("。！？!?；;…，,");
    const juce::String punctStripChars = juce::String::fromUTF8 (
        "，。！？、；：…—·,!?;:~.（）()《》【】\u201c\u201d\u2018\u2019\"'-");

    auto stripPunct = [&] (const juce::String& s) -> juce::String
    {
        juce::String out;
        out.preallocateBytes ((size_t) s.getNumBytesAsUTF8() + 4);
        for (auto p = s.getCharPointer(); ! p.isEmpty(); ++p)
        {
            const auto c = *p;
            if (! punctStripChars.containsChar (c))
                out += juce::String::charToString (c);
        }
        return out.trim();
    };

    auto hasBreakPunct = [&] (const juce::String& p) -> bool
    {
        for (auto cp = p.getCharPointer(); ! cp.isEmpty(); ++cp)
            if (sentBreakChars.containsChar (*cp)) return true;
        return false;
    };

    auto isAsciiAlnum = [] (juce::juce_wchar c) -> bool
    {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };

    bool anyPunct = false;
    for (size_t i = 0; i < wordPunct.size() && i < words.size(); ++i)
    {
        if (hasBreakPunct (wordPunct[i])) { anyPunct = true; break; }
    }

    // 有标点断句时放宽句内停顿阈值，避免气口把一句完整的话劈成两块
    const double effPause   = anyPunct ? 1.20 : 0.65;
    const int    effMaxChar = anyPunct ? 36   : 20;

    struct NavSeg { juce::String text; double start = 0.0; double end = 0.0; };
    std::vector<NavSeg> segs;
    juce::String curText;
    double curStart = 0.0;
    double curEnd   = 0.0;
    bool   hasCur   = false;
    juce::juce_wchar lastChar = 0;

    auto flush = [&]
    {
        if (! hasCur) return;
        const auto clean = curText.trim();
        if (clean.isNotEmpty())
        {
            const double endSec = (curEnd > curStart) ? curEnd : (curStart + 0.08);
            segs.push_back ({ clean, curStart, endSec });
        }
        curText.clear();
        hasCur = false;
        lastChar = 0;
    };

    for (size_t i = 0; i < words.size(); ++i)
    {
        const auto wt = stripPunct (words[i].text);
        if (wt.isEmpty()) continue;

        const double ws = std::isfinite (words[i].start) ? juce::jmax (0.0, words[i].start) : 0.0;
        const double we = (std::isfinite (words[i].end) && words[i].end > ws) ? words[i].end : (ws + 0.08);

        if (hasCur)
        {
            const double gap = ws - curEnd;
            if (gap >= effPause || curText.length() + wt.length() > effMaxChar)
                flush();
        }

        if (! hasCur)
        {
            curStart = ws;
            curEnd   = we;
            curText  = wt;
            hasCur   = true;
        }
        else
        {
            const juce::juce_wchar firstNew = wt[0];
            if (isAsciiAlnum (lastChar) && isAsciiAlnum (firstNew))
                curText += " ";
            curText += wt;
            if (we > curEnd) curEnd = we;
        }
        lastChar = wt[wt.length() - 1];

        if (i < wordPunct.size() && hasBreakPunct (wordPunct[i]))
            flush();
    }
    flush();

    if (segs.empty())
    {
        error = juce::String::fromUTF8 ("没有可导出的有效台词");
        return 0;
    }

    auto xmlEsc = [] (const juce::String& s) -> juce::String
    {
        juce::String r;
        r.preallocateBytes ((size_t) s.getNumBytesAsUTF8() + 16);
        for (auto p = s.getCharPointer(); ! p.isEmpty(); ++p)
        {
            const auto c = *p;
            switch (c)
            {
                case '&':  r += "&amp;";  break;
                case '<':  r += "&lt;";   break;
                case '>':  r += "&gt;";   break;
                case '"':  r += "&quot;"; break;
                case '\'': r += "&apos;"; break;
                default:   r += juce::String::charToString (c); break;
            }
        }
        return r;
    };

    const double secToBeats = bpm / 60.0;
    const juce::String title = outFile.getFileNameWithoutExtension();
    const juce::String bpmStr = juce::String (bpm, 6);

    juce::String metaXml;
    metaXml << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
            << "<MetaData>\n"
            << "  <Title>" << xmlEsc (title) << "</Title>\n"
            << "  <Comment>" << xmlEsc (juce::String::fromUTF8 ("VoxMoments MIDI 导航轨 (BPM=") + juce::String (bpm, 2) + ")") << "</Comment>\n"
            << "</MetaData>\n";

    juce::String projXml;
    projXml << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
            << "<Project version=\"1.0\">\n"
            << "  <Application name=\"VoxMoments\" version=\"0.1.0\" />\n"
            << "  <Transport>\n"
            << "    <Tempo id=\"id_tempo\" name=\"Tempo\" unit=\"bpm\" value=\"" << bpmStr << "\" min=\"20.000000\" max=\"666.000000\" />\n"
            << "    <TimeSignature id=\"id_ts\" numerator=\"4\" denominator=\"4\" />\n"
            << "  </Transport>\n"
            << "  <Structure>\n"
            << "    <Track id=\"trk_master\" name=\"Master\" contentType=\"audio\" loaded=\"true\">\n"
            << "      <Channel id=\"ch_master\" role=\"master\" audioChannels=\"2\" solo=\"false\" />\n"
            << "    </Track>\n"
            << "    <Track id=\"trk_phrase\" name=\"" << xmlEsc (juce::String::fromUTF8 ("台词导航（按句）")) << "\" contentType=\"notes\" loaded=\"true\" color=\"#e5a03c\">\n"
            << "      <Channel id=\"ch_phrase\" role=\"regular\" audioChannels=\"2\" solo=\"false\" destination=\"ch_master\" />\n"
            << "    </Track>\n"
            << "  </Structure>\n"
            << "  <Arrangement id=\"arr_0\">\n"
            << "    <Lanes id=\"lanes_root\" timeUnit=\"beats\">\n"
            << "      <Lanes id=\"lanes_trk_phrase\" track=\"trk_phrase\">\n"
            << "        <Clips id=\"clips_trk_phrase\">\n";

    for (size_t idx = 0; idx < segs.size(); ++idx)
    {
        const double startB = segs[idx].start * secToBeats;
        const double durB   = juce::jmax (0.05, (segs[idx].end - segs[idx].start) * secToBeats);
        const auto startStr = juce::String (startB, 6);
        const auto durStr   = juce::String (durB, 6);
        projXml << "          <Clip name=\"" << xmlEsc (segs[idx].text)
                << "\" time=\"" << startStr
                << "\" duration=\"" << durStr
                << "\" contentTimeUnit=\"beats\" color=\"#e5a03c\">\n"
                << "            <Notes id=\"notes_trk_phrase_" << juce::String ((int) idx) << "\">\n"
                << "              <Note time=\"0.000000\" duration=\"" << durStr
                << "\" channel=\"0\" key=\"60\" vel=\"0.010000\" />\n"
                << "            </Notes>\n"
                << "          </Clip>\n";
    }

    projXml << "        </Clips>\n"
            << "      </Lanes>\n"
            << "    </Lanes>\n"
            << "  </Arrangement>\n"
            << "</Project>\n";

    juce::ZipFile::Builder builder;
    const auto now = juce::Time::getCurrentTime();
    {
        const auto metaUtf8 = metaXml.toRawUTF8();
        builder.addEntry (new juce::MemoryInputStream (metaUtf8, std::strlen (metaUtf8), true),
                          6, "metadata.xml", now);
        const auto projUtf8 = projXml.toRawUTF8();
        builder.addEntry (new juce::MemoryInputStream (projUtf8, std::strlen (projUtf8), true),
                          6, "project.xml", now);
    }

    const auto parentDir = outFile.getParentDirectory();
    if (! parentDir.exists())
        parentDir.createDirectory();

    const auto tmpFile = outFile.getSiblingFile (outFile.getFileName() + ".tmp");
    tmpFile.deleteFile();
    {
        juce::FileOutputStream fos (tmpFile);
        if (fos.failedToOpen())
        {
            error = juce::String::fromUTF8 ("无法创建输出文件（路径只读或权限不足）");
            return 0;
        }
        fos.setPosition (0);
        fos.truncate();
        if (! builder.writeToStream (fos, nullptr))
        {
            fos.flush();
            tmpFile.deleteFile();
            error = juce::String::fromUTF8 ("写入 .dawproject 压缩包失败");
            return 0;
        }
        fos.flush();
    }

    if (! tmpFile.moveFileTo (outFile))
    {
        tmpFile.deleteFile();
        error = juce::String::fromUTF8 ("无法覆盖目标文件（可能正被 Cubase 占用）");
        return 0;
    }

    return (int) segs.size();
}

//==============================================================================
// 工程文件（.vmp）
//   存的是「正在工作的状态」：识别文本、每个词的时间戳与紧随其后的标点、当前机架的
//   插件与参数、电平/声像，外加所有已应用段 —— 打开后整段播放与导出立刻可用，
//   不需要再跑一遍识别。
//   音频不进 .vmp（动辄上百 MB，而工程要能随手拷走）：保存时把原始音频复制到 .vmp
//   同目录，打开时按记下的文件名找回；没跟过来就请用户指一下位置。
juce::File MainComponent::defaultProjectFile() const
{
    // 保存对话框的默认落点：已经关联过工程（保存过或打开过）就还用它，否则落在音频旁边。
    // 注意这里只是「建议」——存哪、叫什么最终由用户在对话框里定。
    if (currentProjectFile.getFullPathName().isNotEmpty())
        return currentProjectFile;

    if (currentAudioFile.getFullPathName().isEmpty())
        return {};

    return currentAudioFile.withFileExtension ("vmp");
}

bool MainComponent::writeProjectFile (const juce::File& vmp, juce::String& error)
{
    if (audioBuffer == nullptr || currentAudioFile.getFullPathName().isEmpty())
    {
        error = juce::String::fromUTF8 ("请先导入音频，再保存工程");
        return false;
    }
    if (words.empty())
    {
        error = juce::String::fromUTF8 ("还没有识别文本，保存不了");
        return false;
    }

    // 实例还在线就现取一份最新参数；只有名字没实例时用槽里缓存的状态（保留 bypassed 开关）
    auto liveSnapshot = [] (const Slot& s)
    {
        SlotSnapshot out;
        out.name       = s.name;
        out.identifier = s.identifier;
        out.bypassed   = s.bypassed;
        if (s.instance != nullptr) s.instance->getStateInformation (out.state);
        else                       out.state = s.state;
        return out;
    };

    std::array<SlotSnapshot, 6> rack;
    for (int i = 0; i < 6; ++i)
        rack[(size_t) i] = liveSnapshot (current.slots[i]);

    auto slotsToJson = [] (const std::array<SlotSnapshot, 6>& slots)
    {
        juce::Array<juce::var> arr;
        for (int i = 0; i < 6; ++i)
        {
            const auto& s = slots[(size_t) i];
            if (s.identifier.isEmpty()) continue;
            juce::DynamicObject::Ptr o = new juce::DynamicObject();
            o->setProperty ("slot",  i);
            o->setProperty ("name",  s.name);
            o->setProperty ("id",    s.identifier);
            o->setProperty ("state", s.state.toBase64Encoding());
            if (s.bypassed)
                o->setProperty ("byp", 1);   // 只有关着才写；老存档没这个键就是启用
            arr.add (juce::var (o));
        }
        return arr;
    };

    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty ("format",     juce::String::fromUTF8 ("VoxMoments-Project"));
    root->setProperty ("version",    1);
    // 音频留在原处不跟着工程拷（一条动辄上百 MB）：记下绝对路径供打开时回指，
    // 另外留个纯文件名，整个文件夹一起搬走时还能按同目录找到。
    root->setProperty ("audio",      currentAudioFile.getFileName());
    root->setProperty ("audioPath",  currentAudioFile.getFullPathName());
    root->setProperty ("sampleRate", sampleRate);
    root->setProperty ("text",       transcriptText);

    juce::Array<juce::var> ws;
    for (size_t i = 0; i < words.size(); ++i)
    {
        juce::DynamicObject::Ptr o = new juce::DynamicObject();
        o->setProperty ("w", words[i].text);
        o->setProperty ("s", words[i].start);
        o->setProperty ("e", words[i].end);
        o->setProperty ("p", i < wordPunct.size() ? wordPunct[i] : juce::String());
        ws.add (juce::var (o));
    }
    root->setProperty ("words", ws);

    juce::DynamicObject::Ptr rackObj = new juce::DynamicObject();
    rackObj->setProperty ("first",  chainMomentFirst);   // 机架此刻对应哪段已应用记录
    rackObj->setProperty ("last",   chainMomentLast);
    rackObj->setProperty ("gainDb", current.gainDb);
    rackObj->setProperty ("pan",    current.pan);
    rackObj->setProperty ("slots",  slotsToJson (rack));
    root->setProperty ("rack", juce::var (rackObj));

    juce::Array<juce::var> ms;
    for (const auto& m : moments)
    {
        juce::DynamicObject::Ptr o = new juce::DynamicObject();
        o->setProperty ("first",  m.firstWord);
        o->setProperty ("last",   m.lastWord);
        o->setProperty ("start",  m.start);
        o->setProperty ("end",    m.end);
        o->setProperty ("gainDb", m.gainDb);
        o->setProperty ("pan",    m.pan);
        o->setProperty ("slots",  slotsToJson (m.slots));
        ms.add (juce::var (o));
    }
    root->setProperty ("moments", ms);

    if (! vmp.getParentDirectory().exists())
        vmp.getParentDirectory().createDirectory();

    const juce::String json = juce::JSON::toString (juce::var (root), true);
    const auto jsonUtf8 = json.toUTF8();
    const size_t jsonBytes = jsonUtf8.sizeInBytes() > 0 ? (jsonUtf8.sizeInBytes() - 1) : 0;

    // 先写同目录临时文件再原子替换，彻底规避 JUCE FileOutputStream 默认 OPEN_ALWAYS + FILE_END
    // 追加写导致二次保存把新 JSON 拼在旧 JSON 后面静默丢改动的问题。
    const juce::File tmp = vmp.getSiblingFile (
        vmp.getFileName() + ".vm_tmp_"
        + juce::String::toHexString (juce::Random::getSystemRandom().nextInt()));
    tmp.deleteFile();
    {
        juce::FileOutputStream out (tmp);
        if (! out.openedOk() || ! out.getStatus().wasOk())
        {
            error = juce::String::fromUTF8 ("工程文件写不进去（路径只读或没权限）：")
                    + vmp.getFullPathName();
            tmp.deleteFile();
            return false;
        }
        out.setPosition (0);
        out.truncate();
        out.write (jsonUtf8.getAddress(), (int) jsonBytes);
        out.flush();
        if (! out.getStatus().wasOk())
        {
            error = juce::String::fromUTF8 ("工程文件写到一半失败：") + vmp.getFullPathName();
            tmp.deleteFile();
            return false;
        }
    }
    if (! tmp.moveFileTo (vmp))
    {
        tmp.deleteFile();
        error = juce::String::fromUTF8 ("工程文件覆盖失败（文件可能正被占用）：")
                + vmp.getFullPathName();
        return false;
    }

    currentProjectFile = vmp;
    return true;
}

// 「保存」右键：只一项「另存为…」。等菜单收掉之后再弹保存对话框，
// 免得两个顶层弹层叠在一起抢焦点（与槽位右键菜单里再开插件选择器同一套路）。
void MainComponent::saveMenu()
{
    if (audioBuffer == nullptr || words.empty())
    {
        setStatus (juce::String::fromUTF8 ("请先导入音频并完成识别，再另存工程"));
        return;
    }

    juce::PopupMenu menu;
    themeMenu (menu);
    menu.addItem (1, juce::String::fromUTF8 ("另存为…"));

    juce::Component::SafePointer<MainComponent> safeThis (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&saveButton),
        [safeThis] (int r)
        {
            if (safeThis == nullptr || r != 1) return;
            safeThis->saveProject (true);
        });
}

void MainComponent::saveProject (bool saveAs)
{
    if (busy.load()) return;   // 识别 / 渲染进行中别抢

    if (audioBuffer == nullptr || words.empty())
    {
        setStatus (juce::String::fromUTF8 ("请先导入音频并完成识别，再")
                   + (saveAs ? juce::String::fromUTF8 ("另存工程")
                             : juce::String::fromUTF8 ("保存工程")));
        return;
    }

    // 左键「保存」和右键「另存为」都要弹对话框让用户定文件名：以前左键直接按音频同名落盘，
    // 存成了什么、存在哪，用户完全不知道，改都没法改。
    // 起点仍然给个合理默认——关联过工程就从那份工程起（顺手改个名），否则落在音频旁边。
    saveAsChooser = std::make_unique<juce::FileChooser> (
        juce::String::fromUTF8 (saveAs ? "另存工程" : "保存工程"),
        defaultProjectFile(), "*.vmp");

    juce::Component::SafePointer<MainComponent> safeThis (this);
    saveAsChooser->launchAsync (
        juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
            | juce::FileBrowserComponent::warnAboutOverwriting,
        [safeThis, saveAs] (const juce::FileChooser& fc)
        {
            if (safeThis == nullptr) return;

            auto target = fc.getResult();
            safeThis->saveAsChooser.reset();
            if (target == juce::File {}) return;
            if (! target.hasFileExtension ("vmp"))
                target = juce::File (target.getFullPathName() + ".vmp");

            juce::String err;
            if (safeThis->writeProjectFile (target, err))
                // 三元和 + 的优先级：整段必须先括起来，否则另存分支会漏掉路径
                safeThis->setStatus ((saveAs ? juce::String::fromUTF8 ("已另存工程：")
                                             : juce::String::fromUTF8 ("已保存工程："))
                                     + target.getFullPathName());
            else
                safeThis->setStatus (err);
        });
}

void MainComponent::openProject()
{
    if (busy.load()) return;

    openProjectChooser = std::make_unique<juce::FileChooser> (
        juce::String::fromUTF8 ("打开工程"),
        currentAudioFile.getFullPathName().isEmpty()
            ? juce::File {} : currentAudioFile.getParentDirectory(),
        "*.vmp");

    juce::Component::SafePointer<MainComponent> safeThis (this);
    openProjectChooser->launchAsync (
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [safeThis] (const juce::FileChooser& fc)
        {
            if (safeThis == nullptr) return;
            const auto picked = fc.getResult();
            safeThis->openProjectChooser.reset();
            if (picked.existsAsFile())
                safeThis->loadProjectFile (picked);
        });
}

bool MainComponent::loadProjectFile (const juce::File& vmp, bool interactive)
{
    if (busy.load())
    {
        setStatus (juce::String::fromUTF8 ("当前有后台任务在跑，完成后再打开工程"));
        return false;
    }

    const auto parsed = juce::JSON::parse (vmp);
    if (! parsed.isObject())
    {
        setStatus (juce::String::fromUTF8 ("工程文件读不了（不是有效的 .vmp）：") + vmp.getFileName());
        return false;
    }

    auto* root = parsed.getDynamicObject();
    if (root == nullptr
        || root->getProperty ("format").toString() != juce::String::fromUTF8 ("VoxMoments-Project"))
    {
        setStatus (juce::String::fromUTF8 ("这个文件不是 VoxMoments 工程：") + vmp.getFileName());
        return false;
    }
    if ((int) root->getProperty ("version") > 1)
    {
        setStatus (juce::String::fromUTF8 ("这个工程是更新版本存的，请先升级程序再打开"));
        return false;
    }

    // 先把内容全解析下来再决定何时落地：音频可能不在同目录，要等用户选完文件
    struct ProjectData
    {
        juce::String text;
        std::vector<Word> words;
        std::vector<juce::String> punct;
        std::vector<BakedMoment> moments;
        BakedMoment rack;
        bool rackValid = false;
    };

    auto data = std::make_shared<ProjectData>();
    data->text = root->getProperty ("text").toString();

    if (auto* arr = root->getProperty ("words").getArray())
    {
        for (const auto& item : *arr)
        {
            if (! item.isObject()) continue;
            auto* o = item.getDynamicObject();
            Word w;
            w.text  = o->getProperty ("w").toString();
            const double ws = (double) o->getProperty ("s");
            const double we = (double) o->getProperty ("e");
            w.start = std::isfinite (ws) ? juce::jmax (0.0, ws) : 0.0;
            w.end   = std::isfinite (we) ? juce::jmax (w.start, we) : w.start;
            data->words.push_back (w);
            data->punct.push_back (o->getProperty ("p").toString());
        }
    }

    if (data->words.empty())
    {
        setStatus (juce::String::fromUTF8 ("工程里没有词表，打开也用不了：") + vmp.getFileName());
        return false;
    }

    auto readSlots = [] (const juce::var& slotsVar)
    {
        std::array<SlotSnapshot, 6> slots;
        if (auto* arr = slotsVar.getArray())
        {
            for (const auto& item : *arr)
            {
                if (! item.isObject()) continue;
                auto* o = item.getDynamicObject();
                if (! o->hasProperty ("slot")) continue;
                const int idx = (int) o->getProperty ("slot");
                if (idx < 0 || idx > 5) continue;
                auto& dst = slots[(size_t) idx];
                dst.name       = o->getProperty ("name").toString();
                dst.identifier = o->getProperty ("id").toString();
                dst.state.reset();
                const juce::String b64 = o->getProperty ("state").toString();
                if (b64.isNotEmpty())
                {
                    // 防恶意/损坏前缀触发 MemoryBlock::fromBase64Encoding 巨额分配抛出 bad_alloc
                    const int dot = b64.indexOfChar ('.');
                    const juce::int64 declared = dot > 0 ? b64.substring (0, dot).getLargeIntValue() : -1;
                    if (declared >= 0 && declared <= 64 * 1024 * 1024)
                    {
                        try
                        {
                            if (! dst.state.fromBase64Encoding (b64))
                                dst.state.reset();
                        }
                        catch (...)
                        {
                            dst.state.reset();
                        }
                    }
                }
                dst.bypassed = (int) o->getProperty ("byp") != 0;
            }
        }
        return slots;
    };

    auto safeGain = [] (const juce::var& v) -> float
    {
        const double d = (double) v;
        return std::isfinite (d) ? (float) juce::jlimit (-24.0, 12.0, d) : 0.0f;
    };
    auto safePan = [] (const juce::var& v) -> float
    {
        const double d = (double) v;
        return std::isfinite (d) ? (float) juce::jlimit (-1.0, 1.0, d) : 0.0f;
    };

    if (auto* arr = root->getProperty ("moments").getArray())
    {
        for (const auto& item : *arr)
        {
            if (! item.isObject()) continue;
            auto* o = item.getDynamicObject();
            if (! o->hasProperty ("first") || ! o->hasProperty ("last")) continue;

            BakedMoment m;
            m.firstWord = (int) o->getProperty ("first");
            m.lastWord  = (int) o->getProperty ("last");
            const double ms = (double) o->getProperty ("start");
            const double me = (double) o->getProperty ("end");
            m.start     = std::isfinite (ms) ? juce::jmax (0.0, ms) : 0.0;
            m.end       = std::isfinite (me) ? juce::jmax (m.start, me) : m.start;
            m.gainDb    = safeGain (o->getProperty ("gainDb"));
            m.pan       = safePan  (o->getProperty ("pan"));
            m.applied   = true;
            m.slots     = readSlots (o->getProperty ("slots"));

            // 词表可能被人改过：落在范围外的段直接丢掉，
            // 否则整段播放会拿越界下标去取词
            if (m.firstWord < 0 || m.lastWord < m.firstWord
                || m.lastWord >= (int) data->words.size())
                continue;

            data->moments.push_back (m);
        }
    }

    if (auto* rackObj = root->getProperty ("rack").getDynamicObject())
    {
        data->rackValid      = true;
        data->rack.firstWord = rackObj->hasProperty ("first") ? (int) rackObj->getProperty ("first") : -1;
        data->rack.lastWord  = rackObj->hasProperty ("last")  ? (int) rackObj->getProperty ("last")  : -1;
        data->rack.gainDb    = safeGain (rackObj->getProperty ("gainDb"));
        data->rack.pan       = safePan  (rackObj->getProperty ("pan"));
        data->rack.slots     = readSlots (rackObj->getProperty ("slots"));
        data->rack.applied   = true;

        if (data->rack.firstWord < 0 || data->rack.lastWord < data->rack.firstWord
            || data->rack.lastWord >= (int) data->words.size())
            data->rack.firstWord = data->rack.lastWord = -1;
    }

    // 音频留在原处，所以按三级找：① 工程记下的路径（相对路径按 .vmp 目录解析）；② .vmp 同目录同名
    // （整个文件夹一起搬走）；③ 与 .vmp 同名的常见音频（早期版本拷过音频，兼容老工程）。
    const juce::File dir = vmp.getParentDirectory();
    const juce::String audioName = root->getProperty ("audio").toString();
    const juce::String audioPath = root->getProperty ("audioPath").toString();
    juce::File audio;
    if (audioPath.isNotEmpty())
        audio = juce::File::isAbsolutePath (audioPath) ? juce::File (audioPath) : dir.getChildFile (audioPath);
    if (! audio.existsAsFile() && audioName.isNotEmpty())
        audio = dir.getChildFile (audioName);
    if (! audio.existsAsFile())
    {
        audio = {};
        const juce::StringArray exts = { ".wav", ".flac", ".aiff", ".aif", ".mp3", ".ogg" };
        for (const auto& e : exts)
        {
            const juce::File cand = dir.getChildFile (vmp.getFileNameWithoutExtension() + e);
            if (cand.existsAsFile()) { audio = cand; break; }
        }
    }

    auto apply = [this, vmp, data]
    {
        stopPlayback();

        words          = data->words;
        wordPunct      = data->punct;
        transcriptText = data->text;
        invalidateSearchIndex();
        // 标点沿用工程里记的：词面可能被用户改过，再拿全文对位只会整体错位
        rebuildPhrases (true);

        moments = data->moments;

        for (auto& s : current.slots) releaseSlot (s, true);
        current = Moment {};

        bool rackAllLoaded = true;
        juce::String rackWarn;
        if (data->rackValid)
        {
            current.gainDb = data->rack.gainDb;
            current.pan    = data->rack.pan;
            // 与手动加载同序（enableAllBuses → prepare → setState），实例优先复用退休池；
            // 用 loadMomentChainDetailed 明确区分「机架有无变化」与「插件是否全部加载成功」。
            const auto res = loadMomentChainDetailed (data->rack);
            rackAllLoaded = res.allLoaded;
            rackWarn      = res.warning;
            chainMomentFirst = data->rack.firstWord;
            chainMomentLast  = data->rack.lastWord;
        }

        selFirst = selLast = -1;
        preciseSelection   = false;
        selStart = selEnd  = 0.0;
        caretWord = -1;
        currentProjectFile = vmp;

        refreshSlotButtons();
        refreshTranscript();
        syncGainPanControls();
        wordViewport.setViewPosition (0, 0);
        repaint();

        juce::String msg = juce::String::fromUTF8 ("已打开工程：") + vmp.getFileName()
                         + juce::String::fromUTF8 (" · ") + juce::String ((int) words.size())
                         + juce::String::fromUTF8 (" 词 · ") + juce::String ((int) moments.size())
                         + juce::String::fromUTF8 (" 段已应用（不用再识别）");
        if (! rackAllLoaded && rackWarn.isNotEmpty())
            msg += juce::String::fromUTF8 (" · ") + rackWarn;
        setStatus (msg);
    };

    if (audio.existsAsFile())
    {
        if (! importAudioFile (audio))
            return false;   // 读不了或正忙：状态栏已说明原因
        apply();
        return true;
    }

    // 音频不在原位：别把词表和机架往一个没有对应音频的界面上硬套（时间戳全对不上），
    // 直接拒绝打开；GUI 路径弹框提示，MCP 非交互路径不弹模态（避免把后续 MCP 锁死）。
    const juce::String shown = audioPath.isNotEmpty() ? audioPath
                                                      : dir.getChildFile (audioName).getFullPathName();
    setStatus (juce::String::fromUTF8 ("找不到这个工程的音频，已取消打开：") + shown);
    if (interactive)
    {
        juce::AlertWindow::showMessageBoxAsync (
            juce::MessageBoxIconType::WarningIcon,
            juce::String::fromUTF8 ("找不到音频文件"),
            juce::String::fromUTF8 ("这个工程记录的音频找不到了：\n") + shown
                + juce::String::fromUTF8 ("\n\n请把它放回上面的位置，或者先用「导入」重新导入音频，再打开这个工程。"),
            juce::String::fromUTF8 ("知道了"),
            this);   // 关联组件：对话框取本组件 LookAndFeel，配色与主界面一致
    }
    return false;
}
// 自检：.vmp「存 → 把界面清干净 → 再打开」往返，逐项比对。
// 覆盖文件读写、音频原地引用（不拷贝）、缺音频时拒绝打开、词表与标点还原、机架插件与参数还原。

//==============================================================================
// 阶段 4：离线渲染
// 思路：输出 = 原音频拷贝；每个 Moment 切出 [start-pad, end+tail] 用插件链处理，
// 核心段 [start,end] 覆盖写回；尾巴段 [end, end+tail] 从段尾起链改喂静音，
// 叠加写回的只有这一段的混响/延迟余响——后续未选中的台词不再被这条链处理。
void MainComponent::renderAndWrite (const juce::File& outFile,
                                    const std::vector<PreparedExportMoment>& prepared,
                                    const std::atomic<bool>* cancelFlag)
{
    if (audioBuffer == nullptr || sampleRate <= 0.0)
        throw std::runtime_error ("音频尚未加载");

    const int numCh    = audioBuffer->getNumChannels();
    const int totalLen = audioBuffer->getNumSamples();
    if (numCh <= 0 || totalLen <= 0)
        throw std::runtime_error ("音频缓冲区为空");

    // 单声道源只要用到声像或任一插件（混响/延迟等会产生立体声湿声），导出升双声道与试听保持一致
    bool needStereo = false;
    for (const auto& pm : prepared)
    {
        if (std::abs (pm.moment.pan) > 1.0e-6f || ! pm.chain.empty())
        {
            needStereo = true;
            break;
        }
    }

    const int outCh = (numCh == 1 && needStereo) ? 2 : numCh;
    juce::AudioBuffer<float> output (outCh, totalLen);
    for (int ch = 0; ch < outCh; ++ch)
        output.copyFrom (ch, 0, *audioBuffer, juce::jmin (ch, numCh - 1), 0, totalLen);

    // 稀疏尾音片段列表：只为每个 Moment 分配 ~1.5s 尾巴缓冲（相比整轨 tailAccum 省掉 1/3 峰值内存），
    // 最后统一叠回 output，依然与「应用顺序」无关、后段核心不会覆盖前段余响。
    struct TailSlice { int start = 0; juce::AudioBuffer<float> buf; };
    std::vector<TailSlice> tailSlices;

    const double padSec  = 0.05;   // 前导余量：避免削掉起音
    const double tailSec = 1.50;   // 尾音余量：给混响/延迟自然延续
    const int blockSize  = 512;

    for (const auto& pm : prepared)
    {
        if (cancelFlag != nullptr && cancelFlag->load()) return;

        const auto& m = pm.moment;
        if (! m.applied || ! std::isfinite (m.start) || ! std::isfinite (m.end) || m.end <= m.start)
            continue;

        const int procCh = juce::jmax (2, pm.procChannels);
        const int latency = juce::jmax (0, pm.totalLatency);

        const int s0 = juce::jlimit (0, totalLen, (int) ((m.start - padSec) * sampleRate));
        const int s1 = juce::jlimit (0, totalLen, (int) ((m.end + tailSec) * sampleRate));
        const int coreS = juce::jlimit (0, totalLen, (int) (m.start * sampleRate));
        const int coreE = juce::jlimit (coreS, totalLen, (int) (m.end * sampleRate));
        const int baseLen = s1 - s0;
        if (baseLen <= 0 || coreE <= coreS) continue;

        // 为插件延迟补偿（PDC）多喂 latency 样本静音，写回时整体前移 latency 样本对齐原拍点
        const int segLen = baseLen + latency;
        juce::AudioBuffer<float> seg (procCh, segLen);
        seg.clear();
        const int realCopy = juce::jlimit (0, baseLen, coreE - s0);
        for (int ch = 0; ch < juce::jmin (2, procCh); ++ch)
        {
            const int srcCh = juce::jmin (ch, numCh - 1);
            if (realCopy > 0)
                seg.copyFrom (ch, 0, *audioBuffer, srcCh, s0, realCopy);
        }

        // 原地零拷贝分块视图过插件链（省去每 512 采样来回两遍 copyFrom）
        juce::MidiBuffer midi;
        if (! pm.chain.empty())
        {
            for (int pos = 0; pos < segLen; pos += blockSize)
            {
                if (cancelFlag != nullptr && cancelFlag->load()) return;
                const int n = juce::jmin (blockSize, segLen - pos);
                juce::AudioBuffer<float> blockView (seg.getArrayOfWritePointers(), procCh, pos, n);
                for (auto* inst : pm.chain)
                    if (inst != nullptr) { midi.clear(); inst->processBlock (blockView, midi); }
            }
        }

        // 插件链之后套用该 Moment 的电平与声像（SIMD applyGain，与试听链路单一真相源）
        vmApplyBalanceGainPan (seg, 0, segLen, m.gainDb, m.pan);

        // 写回（含 PDC 对齐）：核心段覆盖前两声道，尾巴段记入稀疏尾音切片
        const int tailE = juce::jlimit (coreE, totalLen, s1);
        const int tailLen = tailE - coreE;
        const int writeCh = juce::jmin (outCh, 2);

        TailSlice slice;
        if (tailLen > 0)
        {
            slice.start = coreE;
            slice.buf.setSize (writeCh, tailLen, false, true, false);
        }

        for (int ch = 0; ch < writeCh; ++ch)
        {
            const float* processed = seg.getReadPointer (ch);
            float*       dest      = output.getWritePointer (ch);

            const int coreSrcStart = (coreS - s0) + latency;
            const int coreCopyN = juce::jlimit (0, coreE - coreS, segLen - coreSrcStart);
            if (coreSrcStart >= 0 && coreCopyN > 0)
                std::memcpy (dest + coreS, processed + coreSrcStart, (size_t) coreCopyN * sizeof (float));

            if (tailLen > 0)
            {
                const int tailSrcStart = (coreE - s0) + latency;
                const int tailCopyN = juce::jlimit (0, tailLen, segLen - tailSrcStart);
                if (tailSrcStart >= 0 && tailCopyN > 0)
                    std::memcpy (slice.buf.getWritePointer (ch), processed + tailSrcStart,
                                 (size_t) tailCopyN * sizeof (float));
            }
        }

        if (tailLen > 0)
            tailSlices.push_back (std::move (slice));
    }

    if (cancelFlag != nullptr && cancelFlag->load()) return;

    // 统一叠加所有稀疏尾音切片
    for (const auto& ts : tailSlices)
    {
        const int chN = juce::jmin (outCh, ts.buf.getNumChannels());
        const int len = juce::jmin (ts.buf.getNumSamples(), totalLen - ts.start);
        if (len > 0)
            for (int ch = 0; ch < chN; ++ch)
                output.addFrom (ch, ts.start, ts.buf, ch, 0, len);
    }

    // 写 WAV：先写同目录临时文件再原子替换目标文件（彻底避开 JUCE FileOutputStream
    // 默认 OPEN_ALWAYS + FILE_END 追加写导致覆写损坏的坑，并校验打开与写盘状态）。
    const juce::File tmpFile = outFile.getSiblingFile (
        outFile.getFileName() + ".vm_tmp_"
        + juce::String::toHexString (juce::Random::getSystemRandom().nextInt()));
    tmpFile.deleteFile();

    {
        auto rawStream = std::make_unique<juce::FileOutputStream> (tmpFile);
        if (rawStream->failedToOpen())
            throw std::runtime_error ("无法创建输出文件（路径只读或权限不足）");
        rawStream->setPosition (0);
        rawStream->truncate();

        std::unique_ptr<juce::OutputStream> stream (std::move (rawStream));
        juce::WavAudioFormat wavFormat;
        auto opts = juce::AudioFormatWriterOptions {}
                        .withSampleRate (sampleRate)
                        .withNumChannels (outCh)
                        .withBitsPerSample (16);
        auto writer = wavFormat.createWriterFor (stream, opts);
        if (writer == nullptr)
        {
            tmpFile.deleteFile();
            throw std::runtime_error ("无法创建 WAV 写入器");
        }

        if (! writer->writeFromAudioSampleBuffer (output, 0, output.getNumSamples()))
        {
            writer.reset();
            tmpFile.deleteFile();
            throw std::runtime_error ("写入 WAV 数据失败（磁盘空间不足或写入受阻）");
        }
        writer->flush();
    }

    if (! tmpFile.moveFileTo (outFile))
    {
        tmpFile.deleteFile();
        throw std::runtime_error ("无法覆盖目标 WAV 文件（文件可能正被其他程序占用）");
    }
}

