# -*- coding: utf-8 -*-
"""CrispASR 公共层：定位安装、跑命令、中文路径别名、输出 JSON 归一化。

本机千问已从 audio.cpp 迁到 CrispASR（纯 C++，无 Python 依赖），
原 asr_transcript.py / align_transcript.py 依赖的 audiocpp_server 8790 端口与服务端
qwen3-asr / qwen3-aligner 模型都已不存在，改由 crispasr.exe 直接驱动。

crispasr 的两个硬限制（实测，见 千问ASR-使用手册.md 第 8 节）：
  1. --f 打开音频走窄字符 API：路径任一段含中文就 `input file not found`（VAD 导出直接
     解析失败、静默不出文件）。所以输入一律先做 ASCII 别名（同盘硬链接 → 跨盘复制）。
  2. -of 输出前缀含中文时 rc=0 但一个文件都不写。所以输出先写纯 ASCII 临时目录，校验后再落盘。
"""
import ctypes
import functools
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from collections import deque

# ---- 安装位置：优先环境变量，其次便携版（脚本上一级的 CrispASR\）----
ENV_DIR = "CRISPASR_HOME"
# 便携版布局：<根>\VoxMoments.exe + <根>\scripts\*.py + <根>\CrispASR\，
# 整个目录拷到任何机器都能直接用，不依赖本机安装位置。
PORTABLE_DIR = os.path.join (os.path.dirname (os.path.dirname (os.path.abspath (__file__))),
                              "CrispASR")

# ---- 模型文件名（与手册第 2 节一致）----
MODEL_QWEN_GPU    = "qwen3-asr-1.7b-q8_0.gguf"
MODEL_QWEN_CPU    = "qwen3-asr-1.7b-q4_k.gguf"
MODEL_SENSEVOICE  = "sensevoice-small-q4_k.gguf"
MODEL_ALIGNER     = "qwen3-forced-aligner-0.6b-q8_0.gguf"
MODEL_VAD         = "firered-vad.gguf"


class CrispError (RuntimeError):
    pass


# ============================================================================
# 宿主（VoxMoments）进度协议
# ----------------------------------------------------------------------------
#   <progress-file>          每阶段追加一行 VM_PROGRESS\t0.4200\t识别 2/3 段 或 VM_ERROR\t1\t原因
#   <progress-file>.cancel   宿主请我们停手时写下这个空文件
# 当传入 --progress-file 时仅写进度文件、不往 stdout 灌进度（避免未排空管道写满 4KB 死锁）。
PROGRESS_TAG = "VM_PROGRESS"
ERROR_TAG    = "VM_ERROR"
SEP          = "\t"

PROGRESS_FILE = None
CANCEL_FILE   = None


class Cancelled (RuntimeError):
    pass


def set_progress_file (path):
    global PROGRESS_FILE, CANCEL_FILE
    PROGRESS_FILE = os.path.abspath (path) if path else None
    CANCEL_FILE   = PROGRESS_FILE + ".cancel" if PROGRESS_FILE else None


def cancel_requested():
    return CANCEL_FILE is not None and os.path.exists (CANCEL_FILE)


def check_cancel():
    if cancel_requested():
        raise Cancelled ("用户已取消")


def write_progress_line (tag, value_text, detail):
    if PROGRESS_FILE is None:
        return
    try:
        with open (PROGRESS_FILE, "a", encoding="utf-8", newline="") as f:
            f.write (tag + SEP + value_text + SEP + detail + "\n")
    except OSError:
        pass


def force_utf8_stdout():
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure (encoding="utf-8", errors="replace")
        except Exception:
            pass


def emit_progress (value, detail=""):
    v = max (0.0, min (1.0, float (value)))
    val_str = format (v, ".4f")
    if PROGRESS_FILE is not None:
        write_progress_line (PROGRESS_TAG, val_str, detail)
        return
    try:
        line = PROGRESS_TAG + SEP + val_str + SEP + detail
        sys.stdout.write (line + "\n")
        sys.stdout.flush()
    except Exception:
        pass


def emit_error (message):
    one = " ".join (str (message).split())[:400]
    write_progress_line (ERROR_TAG, "1", one)
    if PROGRESS_FILE is None:
        try:
            sys.stdout.write (ERROR_TAG + SEP + one + "\n")
            sys.stdout.flush()
        except Exception:
            pass


def fail (message):
    """失败统一出口：先告诉宿主原因，再按老约定非零退出。"""
    emit_error (message)
    sys.exit (str (message))


def crisp_dir():
    d = os.environ.get (ENV_DIR, "").strip()
    if d:
        return os.path.abspath (d)
    # GPU 便携版以根 crispasr.exe 为标记；纯 CPU 便携版根不放 GPU 引擎，
    # 以 cpu\crispasr.exe 为标记。
    if (os.path.exists (os.path.join (PORTABLE_DIR, "crispasr.exe")) or
        os.path.exists (os.path.join (PORTABLE_DIR, "cpu", "crispasr.exe"))):
        return os.path.abspath (PORTABLE_DIR)
    fail ("未找到 CrispASR：请设置环境变量 " + ENV_DIR + " 指向安装目录，"
          "或将 CrispASR 目录放在脚本上一级")


def _win_short_path (path):
    if os.name != "nt":
        return path
    try:
        buf = ctypes.create_unicode_buffer (1024)
        n = ctypes.windll.kernel32.GetShortPathNameW (path, buf, len (buf))
        if 0 < n < len (buf):
            return buf.value
    except Exception:
        pass
    return path


@functools.lru_cache (maxsize=1)
def ascii_temp_dir():
    """返回一个保证纯 ASCII 且可写的临时目录。

    中文 Windows 用户名下 tempfile.gettempdir()（如 C:\\Users\\张三\\AppData\\Local\\Temp）
    含非 ASCII 字符，传给 crispasr.exe 窄字符 API 会失败。优先用 8.3 短路径，
    若卷未开启短路径则退回系统公共 ASCII 目录。
    """
    candidates = []
    td = tempfile.gettempdir()
    if td:
        candidates.append (td)
        short_td = _win_short_path (td)
        if short_td != td:
            candidates.append (short_td)
    prog_data = os.environ.get ("ProgramData", r"C:\ProgramData")
    candidates.append (os.path.join (prog_data, "VoxMomentsTmp"))
    drive = os.path.splitdrive (crisp_dir())[0] or "C:"
    candidates.append (os.path.join (drive + os.sep, "VoxMomentsTmp"))

    for d in candidates:
        if not d or not d.isascii():
            continue
        try:
            os.makedirs (d, exist_ok=True)
            probe = os.path.join (d, f".vm_wtest_{os.getpid()}")
            with open (probe, "wb") as f:
                f.write (b"ok")
            os.remove (probe)
            return d
        except OSError:
            continue
    return td


def exe_for (cpu):
    """CPU 版必须在 cpu\\ 目录内运行：否则会加载到上级目录的 CUDA 版 ggml.dll，
    两份 ggml 实例冲突直接崩（GGML_ASSERT(prev != ggml_uncaught_exception)）。"""
    root = crisp_dir()
    if cpu:
        d = os.path.join (root, "cpu")
        return os.path.join (d, "crispasr.exe"), d
    return os.path.join (root, "crispasr.exe"), root


def model_path (name):
    return os.path.join (crisp_dir(), "models", name)


def check_install (cpu, need_qwen=True, need_aligner=True, need_vad=True, need_model=None):
    exe, cwd = exe_for (cpu)
    if not os.path.exists (exe):
        raise CrispError (f"找不到 crispasr.exe：{exe}")
    needed = []
    if need_model:
        needed.append (need_model)
    elif need_qwen:
        needed.append (MODEL_QWEN_CPU if cpu else MODEL_QWEN_GPU)
    if need_aligner:
        needed.append (MODEL_ALIGNER)
    if need_vad:
        needed.append (MODEL_VAD)
    for m in needed:
        p = model_path (m)
        if not os.path.exists (p):
            raise CrispError (f"缺少模型：{p}")
    return exe, cwd


_CRISP_PCT     = re.compile (r"progress\s*=\s*(\d+)\s*%")
_CRISP_SLICED  = re.compile (r"progress\s*=\s*\d+\s*%\s*\((\d+)\s*/\s*(\d+)")
_CRISP_NSPLIT  = re.compile (r"processing\s+(\d+)\s+slice")


def make_crisp_sink (lo, hi, label="识别"):
    """把 crispasr 的 progress = 33% (1/3 slices) 单调映射到进度条的 [lo, hi] 段。"""
    best = {"v": lo}

    def push (v, text):
        v = max (lo, min (hi, v))
        if v < best["v"]:
            v = best["v"]
        else:
            best["v"] = v
        emit_progress (v, text)

    def sink (line):
        m = _CRISP_NSPLIT.search (line)
        if m:
            push (lo, "{} 0/{} 段".format (label, int (m.group (1))))
            return
        m = _CRISP_SLICED.search (line)
        if m:
            i, n = int (m.group (1)), max (1, int (m.group (2)))
            frac = max (0.0, min (1.0, i / n))
            push (lo + (hi - lo) * frac, "{} {}/{} 段".format (label, min (i, n), n))
            return
        m = _CRISP_PCT.search (line)
        if m:
            frac = max (0.0, min (1.0, int (m.group (1)) / 100.0))
            push (lo + (hi - lo) * frac, label)
    return sink


def run_stream (args, cwd, label, on_line=None):
    """跑命令，并把每一行输出实时交给 on_line；支持随时通过 .cancel 终止子进程。"""
    check_cancel()
    t0 = time.time()
    env = dict (os.environ)
    env.setdefault ("PYTHONIOENCODING", "utf-8")
    try:
        p = subprocess.Popen (args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, encoding="utf-8", errors="replace", bufsize=1, env=env)
    except OSError as e:
        raise CrispError ("[{}] 启动失败：{}".format (label, e))

    cancelled = {"hit": False}
    done_evt = threading.Event()

    def watchdog():
        while not done_evt.wait (0.25):
            if p.poll() is not None:
                return
            if cancel_requested():
                cancelled["hit"] = True
                try:
                    p.kill()
                except OSError:
                    pass
                return

    threading.Thread (target=watchdog, daemon=True).start()

    tail = deque (maxlen=40)
    try:
        if p.stdout is not None:
            for raw in p.stdout:
                line = raw.rstrip ("\r\n")
                tail.append (line)
                if on_line is not None:
                    try:
                        on_line (line)
                    except Exception:
                        pass
    finally:
        done_evt.set()
        if p.stdout is not None:
            try:
                p.stdout.close()
            except OSError:
                pass
    rc = p.wait()
    dt = time.time() - t0
    if cancelled["hit"] or cancel_requested():
        raise Cancelled ("{}已取消".format (label))
    if rc != 0:
        raise CrispError ("[{}] 失败 rc={}\n{}".format (label, rc, "\n".join (tail)[-1800:]))
    return "\n".join (tail), dt


class AsciiAlias:
    """给含中文的音频造一个纯 ASCII 路径。

    同盘优先硬链接（零拷贝、不占空间），跨盘退回复制到纯 ASCII temp 目录。
    """

    def __init__ (self, path):
        self.src = os.path.abspath (path)
        self.alias = None

    def __enter__ (self):
        if self.src.isascii():
            return self.src
        ext = os.path.splitext (self.src)[1] or ".wav"
        if not ext.isascii():
            ext = ".wav"
        tmpdir = ascii_temp_dir()
        cand = os.path.join (tmpdir, f"vm_crisp_{os.getpid()}_{abs(hash(self.src)) % 10**8}{ext}")
        try:
            if os.path.exists (cand):
                os.remove (cand)
            os.link (self.src, cand)        # 同盘硬链接：无拷贝
            self.alias = cand
            return cand
        except OSError:
            pass
        try:
            shutil.copy2 (self.src, cand)   # 跨盘：复制
            self.alias = cand
            return cand
        except OSError as e:
            raise CrispError (f"音频路径含中文且无法建立 ASCII 别名：{e}")

    def __exit__ (self, *exc):
        if self.alias:
            try:
                os.remove (self.alias)
            except OSError:
                pass
        return False


class TempOut:
    """在纯 ASCII 临时目录下给 crispasr 分配独立输出前缀，退出时统一清理临时产物。

    绝不让 crispasr 直接写最终目标路径：若识别失败或被取消，最终 --out 路径不会被
    原始未校验 JSON 污染，宿主也不会把失败识别误判成「成功 0 词」。
    """

    def __init__ (self, _prefix=None):
        self.tmp = None

    def __enter__ (self):
        tmpdir = ascii_temp_dir()
        self.tmp = os.path.join (
            tmpdir, f"vm_crisp_out_{os.getpid()}_{time.time_ns() % 10**9}")
        return self.tmp

    def __exit__ (self, *exc):
        if self.tmp:
            for ext in (".json", ".txt", ".srt", ".lrc"):
                p = self.tmp + ext
                if os.path.exists (p):
                    try:
                        os.remove (p)
                    except OSError:
                        pass
        return False


def clean_text (s):
    """词文本清洗：去空白与零宽字符，保留标点（标点交给上层做断句）。"""
    if s is None:
        return ""
    s = str (s).replace ("\u200b", "").replace ("\ufeff", "")
    return s.strip ()


# 词尾标点：对齐器会把标点附在最后一个词上（例："者，" / "风。"），
# 而宿主 rebuildPhrases 靠 transcriptText 里的句读点做 LCS 对位断句，
# 词表里若带标点会让 joined 串与 text 串同时含标点 → wordPunct 全空 → 整篇不断句。
# 所以这里统一剥离词尾标点，拼回 transcriptText。
_TAIL_PUNCT = "，。！？、；：…—·,!?;:.~（）()《》【】\u201c\u201d\u2018\u2019"


def split_word_punct (s):
    """'者，' → ('者', '，')；'OK!' → ('OK', '!')；纯标点 → ('标点', '')。"""
    s = clean_text (s)
    if not s:
        return "", ""
    i = len (s)
    while i > 0 and s[i - 1] in _TAIL_PUNCT:
        i -= 1
    if i == 0:                      # 整个词都是标点，保留原样避免空词
        return s, ""
    return s[:i], s[i:]


def _join_texts (texts):
    out = ""
    for t in texts:
        if not t:
            continue
        if out and out[-1].isascii() and out[-1].isalnum() and t[0].isascii() and t[0].isalnum():
            out += " "
        out += t
    return out


def load_recognize_json (path):
    """crispasr -oj -ojf 输出 → (words, text)。"""
    with open (path, encoding="utf-8") as f:
        d = json.load (f)
    segs = d.get ("transcription") or []
    words, texts = [], []
    for s in segs:
        t = clean_text (s.get ("text"))
        if t:
            texts.append (t)
        for w in (s.get ("words") or []):
            txt, _punct = split_word_punct (w.get ("text"))
            if not txt:
                continue
            off = w.get ("offsets") or {}
            a = off.get ("from")
            b = off.get ("to")
            if a is None:
                a = (w.get ("t0") or 0) * 10
            if b is None:
                b = (w.get ("t1") or 0) * 10
            a, b = max (0.0, float (a) / 1000.0), max (0.0, float (b) / 1000.0)
            if b < a:
                a, b = b, a
            words.append ({"word": txt, "start": round (a, 3), "end": round (b, 3)})
    words.sort (key=lambda w: w["start"])
    return words, _join_texts (texts)


def write_result (out_json, words, text, duration):
    dur = 0.0
    if duration is not None:
        try:
            v = float (duration)
            if math.isfinite (v) and v >= 0.0:
                dur = v
        except (TypeError, ValueError):
            pass
    rec = {"words": words, "text": text, "duration": round (dur, 3)}
    tmp = out_json + f".vm_tmp_{os.getpid()}"
    try:
        with open (tmp, "w", encoding="utf-8") as f:
            json.dump (rec, f, ensure_ascii=False, indent=1, allow_nan=False)
        os.replace (tmp, out_json)
    finally:
        if os.path.exists (tmp):
            try:
                os.remove (tmp)
            except OSError:
                pass


def probe_duration (path):
    """时长（秒）。WAV 优先走内置 wave 模块（零子进程）；其它格式如系统有 ffprobe 则探测，否则安全回退 0.0。"""
    if os.path.splitext (path)[1].lower() == ".wav":
        try:
            import wave
            with wave.open (path, "rb") as w:
                fr = float (w.getframerate())
                if fr > 0.0:
                    return w.getnframes() / fr
        except Exception:
            pass
    probe = shutil.which ("ffprobe")
    if probe:
        try:
            p = subprocess.run ([probe, "-v", "error", "-show_entries", "format=duration",
                                 "-of", "default=nw=1:nk=1", path],
                                capture_output=True, text=True, encoding="utf-8", errors="replace",
                                timeout=20)
            if p.returncode == 0:
                v = float ((p.stdout or "").strip())
                if math.isfinite (v) and v >= 0.0:
                    return v
        except (OSError, ValueError, subprocess.SubprocessError):
            pass
    return 0.0
