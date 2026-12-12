# -*- coding: utf-8 -*-
"""VoxMoments 逐字稿对齐：正确文本 + 干声 → 词级时间戳 JSON（CrispASR / 千问 0.6B 对齐器）"""
import argparse
import os
import re
import shutil
import sys
import tempfile

from crispasr_common import (AsciiAlias, Cancelled, CrispError, MODEL_ALIGNER, TempOut,
                              ascii_temp_dir, check_cancel, check_install, emit_error,
                              emit_progress, exe_for, fail, force_utf8_stdout, load_align_json,
                              model_path, probe_duration, run_stream, set_progress_file,
                              write_result)

# 逐字稿清洗：角色名（排除 12:30 纯数字时间戳）、成对舞台提示、LRC 时间戳、段落标记
ROLE_PREFIX = re.compile (r"^\s*(?![0-9·]+\s*[：:])[\u4e00-\u9fa5A-Za-z0-9·]{1,8}\s*[：:]\s*")
STAGE_DIR   = re.compile (r"（[^（）]*）|\([^()]*\)|【[^【】]*】|\[[^\[\]]*\]")
_TS         = re.compile (r"\[\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?\]")            # LRC 时间戳
_SEC_LINE   = re.compile (r"^(?:\[[^\[\]]{1,24}\]|【[^【】]{1,24}】"
                          r"|\([^()]{1,16}\)|（[^（）]{1,16}）)$")
_SEC_HEAD   = re.compile (r"^(?:\[[^\[\]]{1,24}\]|【[^【】]{1,24}】)\s*")
_WORD       = re.compile (r"\w")
# 断句时保留紧随句末标点之后的右引号/右括号，避免把 ” 孤立切到下一行
_SENT_END   = re.compile (r"(?<=[。！？!?；;…])(?![”’\"'）)】\]》」』])")


def _read_text_file (path):
    for enc in ("utf-8-sig", "gb18030"):
        try:
            with open (path, encoding=enc) as f:
                return f.read ()
        except UnicodeDecodeError:
            continue
    with open (path, encoding="utf-8-sig", errors="replace") as f:
        return f.read ()


def clean_transcript (raw, strip_roles=True):
    """逐字稿 → 干净的行列表（含标点；去掉角色名/舞台提示/LRC 时间戳/段落标记）。"""
    lines = []
    for line in raw.splitlines():
        line = _TS.sub ("", line.strip ()).strip ()
        if not line or _SEC_LINE.match (line):
            continue
        if strip_roles:
            while True:
                m = ROLE_PREFIX.match (line)
                if not m:
                    break
                line = line[m.end ():].strip ()
        for _ in range (4):
            new = STAGE_DIR.sub ("", line).strip ()
            if new == line:
                break
            line = new
        for _ in range (3):                       # [Verse 1] 小皮球… 这种行首标记
            new = _SEC_HEAD.sub ("", line).strip ()
            if new == line:
                break
            line = new
        if not line or _SEC_LINE.match (line) or not _WORD.search (line):
            continue
        lines.extend (_split_long (line, 42))
    return lines


def _split_long (ln, limit):
    """超过 limit 词字符的行按句末标点切开，再贪心装箱。"""
    if len (_WORD.findall (ln)) <= limit:
        return [ln]
    parts = [p for p in _SENT_END.split (ln) if p.strip ()]
    out, cur = [], ""
    for p in parts:
        if cur and len (_WORD.findall (cur + p)) > limit:
            out.append (cur)
            cur = p
        else:
            cur += p
    if cur:
        out.append (cur)
    return out


def main():
    force_utf8_stdout()
    ap = argparse.ArgumentParser()
    ap.add_argument ("--wav", required=True, help="角色干声")
    ap.add_argument ("--text", required=True, help="正确逐字稿 txt（UTF-8 / GB18030，支持 LRC 时间戳）")
    ap.add_argument ("--out", default=None, help="输出 JSON（默认 <wav目录>/words_aligned.json）")
    ap.add_argument ("--cpu", action="store_true", help="用 cpu\\crispasr.exe（不占显存）")
    ap.add_argument ("--no-segment", action="store_true", help=argparse.SUPPRESS)  # 兼容旧调用
    ap.add_argument ("--keep-roles", action="store_true", help="不剥离角色名前缀")
    ap.add_argument ("--progress-file", default="",
                     help="进度文件（宿主读它画进度条；同目录 .cancel 表示请我们停手）")
    a = ap.parse_args()
    set_progress_file (a.progress_file)
    emit_progress (0.01, "准备对齐")

    wav = os.path.abspath (a.wav)
    if not os.path.exists (wav):
        fail (f"音频不存在: {wav}")
    if not os.path.exists (a.text):
        fail (f"台词稿不存在: {a.text}")

    lines = clean_transcript (_read_text_file (a.text), strip_roles=not a.keep_roles)
    if not lines:
        fail ("逐字稿清洗后为空，请检查文本")

    out = os.path.abspath (a.out or os.path.join (os.path.dirname (wav), "words_aligned.json"))
    os.makedirs (os.path.dirname (out), exist_ok=True)

    emit_progress (0.05, "检查 CrispASR 与对齐模型")
    try:
        exe = check_install (a.cpu, need_qwen=False, need_aligner=True, need_vad=False)
    except CrispError as e:
        fail (str (e))
    _, cwd = exe_for (a.cpu)
    aligner = model_path (MODEL_ALIGNER)
    if not os.path.exists (aligner):
        fail (f"缺少对齐模型: {aligner}")

    tag = "align/CPU" if a.cpu else "align/GPU"
    print (f"[{tag}] 跳过识别 → 强制对齐，{len (lines)} 行", flush=True)

    words, text, duration = [], "", 0.0
    with TempOut (out) as of:
        with AsciiAlias (wav) as audio:
            check_cancel()
            duration = probe_duration (audio)
            # --text-file / --align-output 同样走窄字符路径：全部放纯 ASCII temp
            tmpdir = tempfile.mkdtemp (prefix="vm_align_", dir=ascii_temp_dir())
            txtpath = os.path.join (tmpdir, "lines.txt")
            js = of + ".json"
            try:
                with open (txtpath, "w", encoding="utf-8", newline="\n") as f:
                    f.write ("\n".join (lines) + "\n")
                check_cancel()
                cmd = [exe, "--align-only", "-am", aligner, "-f", audio,
                       "--text-file", txtpath, "--align-format", "json",
                       "--align-granularity", "segment", "--align-output", js]
                emit_progress (0.30, "强制对齐中…")
                try:
                    _, dt = run_stream (cmd, cwd, "align")
                except Cancelled:
                    raise
                except CrispError as e:
                    fail (str (e))
                emit_progress (0.86, "对齐完成，整理词表")
                print (f"[{tag}] 对齐完成 {dt:.1f}s", flush=True)
            finally:
                shutil.rmtree (tmpdir, ignore_errors=True)

        jsonp = of + ".json"
        if not os.path.exists (jsonp):
            fail ("对齐器跑完了但没写出 JSON，请检查临时目录权限")

        emit_progress (0.92, "解析对齐结果")
        try:
            words, text = load_align_json (jsonp)
        except Exception as e:
            fail (f"解析对齐结果失败: {e}")

    if not words:
        fail ("对齐结果为空（台词稿与音频可能不是同一版本）")

    emit_progress (0.97, "写入词表")
    write_result (out, words, text, duration)
    emit_progress (1.0, "完成，共 {} 词".format (len (words)))
    n_lyr = len (re.findall (r"[\u4e00-\u9fff]", "".join (lines)))
    n_al = len (re.findall (r"[\u4e00-\u9fff]", "".join (w["word"] for w in words)))
    if n_lyr and n_al < n_lyr * 0.95:
        print (f"[warn] 只对上 {n_al}/{n_lyr} 字，台词稿和音频可能不匹配", flush=True)
    print (f"完成: {len (words)} 词 → {out}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Cancelled:
        emit_error ("已取消")
        sys.exit (143)          # 143 = 被取消：宿主据此显示"已取消对齐"，不算失败
    except SystemExit:
        raise
    except Exception as exc:
        fail (f"对齐脚本异常: {exc}")
