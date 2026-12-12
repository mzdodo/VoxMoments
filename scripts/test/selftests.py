"""VoxMoments 自检回归 runner.

用法:
    python scripts\\test\\selftests.py              # 跑全部
    python scripts\\test\\selftests.py timeline chain   # 只跑指定用例

需要能读 %APPDATA%\\VoxMoments\\KnownPlugins.xml 并加载 VST3（沙箱里要提权）。
每个用例启动一次 EXE，等它自己写出 JSON/文本后 taskkill。

判读规则:
  - 有 gate 字段的用例：gate=="pass" 才算过。
  - 无 gate 字段的用例：用 expect 里的键值逐项核对（playall / wordedit 这类只导出现状的用例）。
  - 别再用「所有 0 都是失败」这种粗判：windowBefore=0、playingAfterSecondSpace=false
    这类是期望值，见下方注释。
"""

import io
import json
import os
import subprocess
import sys
import tempfile
import time

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")

T = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(T))
EXE = os.environ.get("VM_EXE") or os.path.join(REPO, "build", "VoxMoments_artefacts", "Release", "VoxMoments.exe")
# Win32 GetTempPathW（JUCE File::tempDirectory）优先读 TMP，再读 TEMP
TEMP = os.environ.get("TMP") or os.environ.get("TEMP") or tempfile.gettempdir()
CLIP = os.path.join(T, "clip.wav")
W27 = os.path.join(T, "words_asr.json")
W110 = os.path.join(T, "words_long.json")
W300 = os.path.join(T, "words_300.json")

# (名称, 参数, 输出文件, 等待秒, gate 模式, 期望键值)
#   gate 模式: "gate"    -> 看 gate 字段
#              "expect"  -> 看 expect
CASES = [
    # 循环用例现在要真的跑满两圈才判（采样窗口按段长算）；还多了一段「从段前播入
    # 武装段驻留循环」的阶段二/三，留足等待时间
    ("momentloop", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-momentloop"],
     TEMP + r"\vm_momentloop_test.json", 30, "gate", {}),
    ("waveform", ["--test-load=" + CLIP, "--test-waveform"],
     TEMP + r"\vm_waveform_test.json", 12, "gate", {}),

    # 响度逐窗拉平：合成信号自检（直接测 DSP，不依赖声卡/插件）
    ("lufs", ["--test-lufs"],
     TEMP + r"\vm_lufs_test.json", 12, "gate", {}),

    ("restore", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-select=6,14", "--test-restore"],
     TEMP + r"\vm_restore_test.json", 25, "gate", {}),

    # 光标回到已做效果那段：词区间 + 波形选区（含拖过把手的精确时间）要一起读回
    ("caretselect", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-select=6,14", "--test-caretselect"],
     TEMP + r"\vm_caretselect_test.json", 20, "gate", {}),

    # 复位后推子归 0、槽位清空：这些 0 是期望值
    ("ctrlreset", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-select=8", "--test-ctrlreset"],
     TEMP + r"\vm_ctrlreset_test.json", 12, "gate", {}),

    # 插槽左侧小开关：禁用中也照样记插件+参数（带 bypass 标记），恢复后渲染又算它
    ("bypass", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-select=6,14", "--test-bypass"],
     TEMP + r"\vm_bypass_test.json", 20, "gate", {}),

    # 关掉插件 -> 切到别的选区 -> 点回来：插件必须还在且仍是禁用态
    ("bypassround", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-select=6,14",
                      "--test-bypassround"],
     TEMP + r"\vm_bypassround_test.json", 22, "gate", {}),

    ("handlerange", ["--test-load=" + CLIP, "--test-words=" + W110, "--test-select=6,30", "--test-handlerange"],
     TEMP + r"\vm_handlerange_test.json", 14, "gate", {}),

    # 波形主体拖动=拉选区（点击仍=放指针）+ 台词区同词拖动=1词选区、继续拖可扩展
    ("bodysel", ["--test-load=" + CLIP, "--test-words=" + W110, "--test-bodysel"],
     TEMP + r"\vm_bodysel_test.json", 18, "gate", {}),

    ("clickrestore", ["--test-load=" + CLIP, "--test-words=" + W300,
                      "--test-clickrestore=" + TEMP + r"\vm_clickrestore_test.json"],
     TEMP + r"\vm_clickrestore_test.json", 20, "gate", {}),

    # 退休池复用（sameAddress=1）。retiredLeft=0 是正常的：用例把实例又取回装进槽了
    ("instancereuse", ["--test-load=" + CLIP,
                       "--test-instancereuse=" + TEMP + r"\vm_instancereuse_test.json"],
     TEMP + r"\vm_instancereuse_test.json", 45, "gate", {}),

    ("remove", ["--test-load=" + CLIP, "--test-words=" + W300,
                "--test-remove=" + TEMP + r"\vm_remove_test.json"],
     TEMP + r"\vm_remove_test.json", 14, "gate", {}),

    ("noselection", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-noselection"],
     TEMP + r"\vm_noselection_test.json", 25, "gate", {}),

    # 整段播放：播放头确实离开 0 即通过。plugins=0 是因为本用例不挂插件
    ("playall", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-playall",
                 "--test-playall-moment=4,9,3"],
     TEMP + r"\vm_playall_test.json", 14, "expect",
     {"playing": 1, "moments": 1, "layers": 1}),

    # 带插件的整段播放：plugins=1 说明整段链路真的建起了实例
    ("playallplug", ["--test-load=" + CLIP, "--test-words=" + W27, "--test-playall",
                     "--test-playall-moment=4,9,3", "--test-playall-plugin=ValhallaRoom"],
     TEMP + r"\vm_playall_test.json", 20, "expect",
     {"playing": 1, "moments": 1, "layers": 1, "plugins": 1}),

    ("timeline", ["--test-timeline=" + CLIP, "--test-timeline-out=" + TEMP + r"\vm_timeline_check.json"],
     TEMP + r"\vm_timeline_check.json", 30, "gate", {}),

    # 离线渲染挂真实插件：分段增益/声像/插件处理全 ok
    ("timelineplug", ["--test-timeline=" + CLIP, "--test-timeline-plugin=ValhallaRoom",
                      "--test-timeline-out=" + TEMP + r"\vm_timeline_check.json"],
     TEMP + r"\vm_timeline_check.json", 45, "gate", {}),

    ("chain", ["--test-load=" + CLIP, "--test-words=" + W300,
               "--test-chain=" + TEMP + r"\vm_chain_test.json"],
     TEMP + r"\vm_chain_test.json", 20, "gate", {}),

    # 判据用 modalRightImmediate（右键菜单同步进模态，立刻读才数得到）
    ("slotclick", ["--test-slotclick"], TEMP + r"\vm_slotclick_test.json", 15, "gate", {}),

    # 改词：110 词里第 2..5 共 4 词换成 6 字 → 110-4+6=112，标点须跟着词走
    ("wordedit", ["--test-load=" + CLIP, "--test-words=" + W110,
                  "--test-wordedit=2,5,我们一起努力",
                  "--test-wordedit-out=" + TEMP + r"\vm_wordedit.json"],
     TEMP + r"\vm_wordedit.json", 15, "expect", {"words": 112, "punct": 112}),

    ("search", ["--test-load=" + CLIP, "--test-words=" + W110, "--test-search"],
     TEMP + r"\vm_search_test.json", 15, "gate", {}),

    # playingAfterSecondSpace=false 是期望：第二下空格应当停止播放
    ("searchplay", ["--test-load=" + CLIP, "--test-words=" + W110, "--test-search-play"],
     TEMP + r"\vm_search_play_test.json", 15, "gate", {}),

    # 档位在按钮内右侧之后：那块坐标仍归「识别」按钮（命中测试 + 合成右键弹菜单）
    ("tierclick", ["--test-tierclick=" + TEMP + r"\vm_tierclick_test.json"],
     TEMP + r"\vm_tierclick_test.json", 15, "gate", {}),

    # 槽位左侧的禁用小开关：窄窗 / 宽窗两档都要 6 个可点、不与槽位按钮重叠
    ("racknarrow", ["--test-layout=" + TEMP + r"\vm_rack_layout_narrow.json,1280,720"],
     TEMP + r"\vm_rack_layout_narrow.json", 12, "gate", {}),

    ("rackwide", ["--test-layout=" + TEMP + r"\vm_rack_layout_wide.json,1720,1040"],
     TEMP + r"\vm_rack_layout_wide.json", 12, "gate", {}),

    # .vmp 工程往返：存 → 清空界面 → 打开 → 比对（音频跟着复制、词表/标点/插件参数还原）
    ("vmp", ["--test-load=" + CLIP, "--test-words=" + W27,
            "--test-vmp=" + TEMP + r"\vm_vmp_test.json"],
     TEMP + r"\vm_vmp_test.json", 25, "gate", {}),

    ("asrhw", ["--test-asrhw=" + TEMP + r"\asrhw.json"], TEMP + r"\asrhw.json", 12, "gate", {}),
    # 声卡：验证设备类型清单里有 ASIO（JUCE_ASIO=1 编译路径），ASIO 驱动数只记录不硬校验
    ("audiodev", ["--test-audiodev"], TEMP + r"\vm_audiodev_test.json", 10, "gate", {}),
    # 声卡挑选：真开第一台 ASIO 驱动（48000/256）再回默认。依赖本机有空闲 ASIO 驱动；
    # 若驱动被别的宿主独占会 fail，属有效结论（ASIO 独占语义）
    ("audiodevpick", ["--test-audiodev-pick"], TEMP + r"\vm_audiodev_pick_test.json", 15, "gate", {}),
]


def kill():
    subprocess.run(["taskkill", "/F", "/IM", "VoxMoments.exe"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def load_any(path):
    with open(path, encoding="utf-8-sig", errors="replace") as f:
        raw = f.read()
    try:
        parsed = json.loads(raw)
        if isinstance(parsed, dict):
            return parsed
        return {"__non_dict__": parsed}
    except Exception:
        d = {}
        for line in raw.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                vs = v.strip()
                if vs.lstrip("-").isdigit():
                    try:
                        vs = int(vs)
                    except ValueError:
                        pass
                d[k.strip()] = vs
        return d if d else {"__raw__": raw[:400]}


def run(name, args, outfile, wait, mode, expect):
    if os.path.exists(outfile):
        try:
            os.remove(outfile)
        except OSError as e:
            kill()
            time.sleep(0.3)
            try:
                os.remove(outfile)
            except OSError:
                print("%-14s FAIL 无法删除旧产物 %s: %s" % (name, outfile, e))
                return False

    proc = subprocess.Popen([EXE] + args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    deadline = time.time() + wait
    while time.time() < deadline and not os.path.exists(outfile):
        if proc.poll() is not None:
            break
        time.sleep(0.2)
    alive = proc.poll() is None
    if alive:
        time.sleep(0.25)
        proc.kill()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            kill()

    if not os.path.exists(outfile):
        print("%-14s NO-OUTPUT%s" % (name, "  (进程提前退出 rc=%s)" % proc.returncode if not alive else ""))
        return False

    d = load_any(outfile)

    if mode == "gate":
        ok = d.get("gate") == "pass"
        detail = "" if ok else json.dumps(d, ensure_ascii=False)[:400]
    else:
        bad = {k: d.get(k) for k, want in expect.items() if d.get(k) != want}
        ok = not bad
        detail = json.dumps(bad, ensure_ascii=False)[:400] if bad else ""

    print("%-14s %-4s %s" % (name, "PASS" if ok else "FAIL", detail))
    return ok


if __name__ == "__main__":
    only = set(sys.argv[1:])
    known = {c[0] for c in CASES}
    unknown = sorted(only - known)
    if unknown:
        print("未知用例名: " + ", ".join(unknown))
        sys.exit(2)
    kill()
    results = []
    for c in CASES:
        if only and c[0] not in only:
            continue
        results.append((c[0], run(*c)))
    kill()

    failed = [n for n, ok in results if not ok]
    print("-" * 50)
    print("%d/%d passed" % (len(results) - len(failed), len(results)))
    if failed or not results:
        if failed:
            print("FAILED: " + ", ".join(failed))
        sys.exit(1)
