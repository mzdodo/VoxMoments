#pragma once

// 逐窗（短时）响度拉平：把一段音频内部忽大忽小的段落，分别朝目标 LUFS 拉近。
//
// 与「整段 integrated LUFS 归一化」的区别：整段只算一个增益、整段平移，段间差异不变；
// 这里按 400 ms 短时窗逐段测响度、逐段算增益，再把增益包络平滑插值到每个采样点，
// 因此波形上原本大小不一的段落会被拉平。
//
// 算法（ITU-R BS.1770-4 简化、无门控，专供电平管理而非广播合规测量）：
//   1) K 加权：每声道两级双二阶（高频架 + RLB 高通），系数按采样率实时算。
//   2) 400 ms 窗、50% 重叠，逐窗算加权均方 → LUFS = -0.691 + 10 log10(meanSquare)。
//   3) 逐窗增益 = clamp(target - lufs, -range, +range)，range 默认 ±12 dB。
//   4) 近乎静音的窗（低于 noiseFloorDb，默认 -60 LUFS）不加增益，防止把底噪抬起来。
//   5) 窗增益先做一次前后 3 点平滑，再线性插值到每采样点（attack/release 不对称可选）。
//   6) 真峰值保护：处理后每窗峰值 > ceiling（默认 -1 dBFS）则整体回退，避免削波。
//
// 纯头文件、只依赖 JUCE 基础容器；被 MainComponent_Audio.cpp 与自检共同 include。

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace vmLoudness
{
    struct Biquad
    {
        double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double x1 = 0, x2 = 0, y1 = 0, y2 = 0;

        void reset() noexcept { x1 = x2 = y1 = y2 = 0; }

        double process (double x) noexcept
        {
            const double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = x;
            y2 = y1; y1 = y;
            return y;
        }
    };

    // RBJ cookbook：高频架（BS.1770 stage 1，+4 dB @ 1681.97 Hz，Q=0.707175）
    inline Biquad makeHighShelf (double fs)
    {
        const double f0 = 1681.974450955533;
        const double Q  = 0.7071752369554196;
        const double A  = std::pow (10.0, 3.999843853973347 / 40.0);
        const double w0 = 2.0 * juce::MathConstants<double>::pi * f0 / fs;
        const double cw = std::cos (w0), sw = std::sin (w0);
        const double alpha = sw / (2.0 * Q);
        const double sqA = 2.0 * std::sqrt (A);

        Biquad f;
        const double a0 = (A + 1.0) - (A - 1.0) * cw + sqA * alpha;
        f.b0 = (A * ((A + 1.0) + (A - 1.0) * cw + sqA * alpha)) / a0;
        f.b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cw)) / a0;
        f.b2 = (A * ((A + 1.0) + (A - 1.0) * cw - sqA * alpha)) / a0;
        f.a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cw)) / a0;
        f.a2 = ((A + 1.0) - (A - 1.0) * cw - sqA * alpha) / a0;
        return f;
    }

    // RBJ cookbook：RLB 高通（BS.1770 stage 2，38.135 Hz，Q=0.500327）
    inline Biquad makeRlbHighPass (double fs)
    {
        const double f0 = 38.13547087602444;
        const double Q  = 0.5003270373238773;
        const double w0 = 2.0 * juce::MathConstants<double>::pi * f0 / fs;
        const double cw = std::cos (w0), sw = std::sin (w0);
        const double alpha = sw / (2.0 * Q);

        Biquad f;
        const double a0 = 1.0 + alpha;
        f.b0 = ((1.0 + cw) / 2.0) / a0;
        f.b1 = (-(1.0 + cw)) / a0;
        f.b2 = ((1.0 + cw) / 2.0) / a0;
        f.a1 = (-2.0 * cw) / a0;
        f.a2 = (1.0 - alpha) / a0;
        return f;
    }

    struct Result
    {
        double beforeLufs = 0.0;      // 处理前 integrated（无门控）
        double afterLufs  = 0.0;      // 处理后 integrated
        double beforeSpreadDb = 0.0;  // 处理前各窗响度的 max-min
        double afterSpreadDb  = 0.0;  // 处理后各窗响度的 max-min
        double appliedMaxDb   = 0.0;  // 最大施加增益绝对值
        double ceilingTrimDb  = 0.0;  // 真峰值保护整体回退量
        int    windows = 0;
        bool   ok = false;
    };

    // 计算整段（逐窗平均）LUFS，无门控——用于状态栏回报与自检闭环。
    inline double integratedLufs (const std::vector<double>& windowLufs)
    {
        double sum = 0.0;
        int n = 0;
        for (double l : windowLufs)
        {
            if (! std::isfinite (l)) continue;
            sum += std::pow (10.0, l / 10.0);
            ++n;
        }
        if (n == 0) return -100.0;
        return -0.691 + 10.0 * std::log10 (sum / (double) n);
    }

    // 主入口：就地改写 buffer。targetLufs 通常 -16；rangeDb 限制单窗修正幅度。
    inline Result normalise (juce::AudioBuffer<float>& buf, double fs,
                             double targetLufs = -16.0, double rangeDb = 12.0,
                             double noiseFloorDb = -60.0, double ceilingDb = -1.0)
    {
        Result r;
        const int chans = buf.getNumChannels();
        const int len   = buf.getNumSamples();
        if (chans <= 0 || len <= 0 || fs <= 0.0) return r;

        const int winLen  = juce::jmax (64, (int) std::lround (fs * 0.4));   // 400 ms
        const int hopLen  = juce::jmax (32, winLen / 2);                     // 50% 重叠
        const int nWin    = (len >= winLen) ? 1 + (len - winLen) / hopLen : 1;

        // ---- 1) K 加权后的平方和（逐窗、逐声道） ----
        std::vector<std::vector<Biquad>> shelf (chans), rlb (chans);
        for (int c = 0; c < chans; ++c)
        {
            shelf[c].push_back (makeHighShelf (fs));
            rlb[c].push_back   (makeRlbHighPass (fs));
        }

        std::vector<double> winLufs ((size_t) nWin, -100.0);
        std::vector<double> winPeak ((size_t) nWin, 0.0);

        for (int w = 0; w < nWin; ++w)
        {
            const int start = w * hopLen;
            const int end   = juce::jmin (len, start + winLen);
            if (end <= start) continue;

            for (int c = 0; c < chans; ++c)
            {
                shelf[c][0].reset();
                rlb[c][0].reset();
            }

            double sumSq = 0.0;
            double peak = 0.0;
            for (int i = start; i < end; ++i)
            {
                double chSum = 0.0;
                for (int c = 0; c < chans; ++c)
                {
                    const double x  = (double) buf.getSample (c, i);
                    const double y0 = shelf[c][0].process (x);
                    const double y  = rlb[c][0].process (y0);
                    chSum += y * y;
                    peak = juce::jmax (peak, std::abs (x));
                }
                sumSq += chSum / (double) chans;
            }
            const double ms = sumSq / (double) (end - start);
            winLufs[(size_t) w] = (ms > 1.0e-12)
                                ? (-0.691 + 10.0 * std::log10 (ms)) : -100.0;
            winPeak[(size_t) w] = peak;
        }

        // 活跃窗以「处理前」为准并固定下来：前后必须用同一组窗统计段间差，
        // 否则原本低于阈值的静音窗被增益抬进统计，会让 afterSpread 虚高（假象）。
        // 语音活跃阈值取 -45 LUFS：比 noiseFloor 高，只统计真正有声的段落。
        const double voiceFloorDb = -45.0;
        std::vector<int> activeIdx;
        for (int w = 0; w < nWin; ++w)
            if (winLufs[(size_t) w] > voiceFloorDb) activeIdx.push_back (w);
        if (activeIdx.empty())
            for (int w = 0; w < nWin; ++w) activeIdx.push_back (w);   // 全静音时至少有一组

        auto spreadOf = [&] (const std::vector<double>& v) -> double
        {
            double lo = 1.0e9, hi = -1.0e9;
            for (int w : activeIdx)
            {
                const double l = v[(size_t) w];
                lo = juce::jmin (lo, l); hi = juce::jmax (hi, l);
            }
            return (hi > lo) ? hi - lo : 0.0;
        };
        auto integratedOf = [&] (const std::vector<double>& v) -> double
        {
            std::vector<double> subset;
            subset.reserve (activeIdx.size());
            for (int w : activeIdx) subset.push_back (v[(size_t) w]);
            return integratedLufs (subset);
        };

        r.beforeLufs = integratedOf (winLufs);
        r.beforeSpreadDb = spreadOf (winLufs);
        r.windows = nWin;

        // ---- 2) 逐窗目标增益（含噪声保护 + 峰值天花板） ----
        const double ceilingLinear = std::pow (10.0, ceilingDb / 20.0);
        std::vector<double> winGain ((size_t) nWin, 0.0);
        for (int w = 0; w < nWin; ++w)
        {
            const double l = winLufs[(size_t) w];
            if (! std::isfinite (l) || l < noiseFloorDb)
            {
                winGain[(size_t) w] = 0.0;   // 静音窗不动，别把底噪抬起来
                continue;
            }
            double g = juce::jlimit (-rangeDb, rangeDb, targetLufs - l);

            // 单窗峰值保护：g 施加后不得超过天花板
            const double p = winPeak[(size_t) w];
            if (p > 1.0e-9)
                g = juce::jmin (g, 20.0 * std::log10 (ceilingLinear / p));
            winGain[(size_t) w] = g;
            r.appliedMaxDb = juce::jmax (r.appliedMaxDb, std::abs (g));
        }

        // ---- 3) 窗间平滑（前后各 1 窗的三点均值），防增益跳变产生台阶 ----
        std::vector<double> smooth = winGain;
        for (int w = 0; w < nWin; ++w)
        {
            const int a = juce::jmax (0, w - 1), b = juce::jmin (nWin - 1, w + 1);
            smooth[(size_t) w] = (winGain[(size_t) a] + winGain[(size_t) w] + winGain[(size_t) b]) / 3.0;
        }

        // ---- 4) 线性插值到每采样点并施加 ----
        // 增益定义在窗中心；窗 w 中心 = w*hopLen + winLen/2。首尾用最近值夹住。
        auto gainAt = [&] (int i) -> double
        {
            const double center0 = (double) winLen * 0.5;
            if (i <= center0) return smooth[0];
            const double pos = ((double) i - center0) / (double) hopLen;
            const int w0 = (int) std::floor (pos);
            if (w0 >= nWin - 1) return smooth[(size_t) (nWin - 1)];
            const double t = pos - (double) w0;
            return smooth[(size_t) w0] * (1.0 - t) + smooth[(size_t) (w0 + 1)] * t;
        };

        for (int i = 0; i < len; ++i)
        {
            const double gainDb = gainAt (i);
            if (std::abs (gainDb) < 1.0e-6) continue;
            const float g = (float) std::pow (10.0, gainDb / 20.0);
            for (int c = 0; c < chans; ++c)
                buf.setSample (c, i, buf.getSample (c, i) * g);
        }

        // ---- 5) 整体峰值兜底（插值后仍可能瞬时越限） ----
        double globalPeak = 0.0;
        for (int i = 0; i < len; ++i)
            for (int c = 0; c < chans; ++c)
                globalPeak = juce::jmax (globalPeak, (double) std::abs (buf.getSample (c, i)));
        if (globalPeak > ceilingLinear && globalPeak > 1.0e-9)
        {
            const double trimDb = 20.0 * std::log10 (ceilingLinear / globalPeak);
            const float trim = (float) std::pow (10.0, trimDb / 20.0);
            for (int c = 0; c < chans; ++c)
                for (int i = 0; i < len; ++i)
                    buf.setSample (c, i, buf.getSample (c, i) * trim);
            r.ceilingTrimDb = trimDb;
        }

        // ---- 6) 复测（用同一口径，便于闭环断言） ----
        std::vector<double> afterLufs ((size_t) nWin, -100.0);
        for (int w = 0; w < nWin; ++w)
        {
            const int start = w * hopLen;
            const int end   = juce::jmin (len, start + winLen);
            if (end <= start) continue;

            for (int c = 0; c < chans; ++c)
            {
                shelf[c][0].reset();
                rlb[c][0].reset();
            }
            double sumSq = 0.0;
            for (int i = start; i < end; ++i)
            {
                double chSum = 0.0;
                for (int c = 0; c < chans; ++c)
                {
                    const double x  = (double) buf.getSample (c, i);
                    const double y  = rlb[c][0].process (shelf[c][0].process (x));
                    chSum += y * y;
                }
                sumSq += chSum / (double) chans;
            }
            const double ms = sumSq / (double) (end - start);
            afterLufs[(size_t) w] = (ms > 1.0e-12)
                                  ? (-0.691 + 10.0 * std::log10 (ms)) : -100.0;
        }
        r.afterLufs = integratedOf (afterLufs);
        r.afterSpreadDb = spreadOf (afterLufs);   // 与 before 同一组活跃窗，口径一致
        r.ok = true;
        return r;
    }
}
