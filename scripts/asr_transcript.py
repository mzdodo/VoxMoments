# -*- coding: utf-8 -*-
"""VoxMoments 无稿识别：干声 → 词级时间戳 JSON（CrispASR / 千问 Qwen3-ASR 1.7B）

用法:
  python asr_transcript.py --wav 角色干声.wav
  python asr_transcript.py --wav xxx.wav --out words.json
  python asr_transcript.py --wav xxx.wav --cpu            # 纯 CPU（Q4_K）
  python asr_transcript.py --wav xxx.wav --context "李捣蛋，卢师傅"   # 热词
  python asr_transcript.py --wav xxx.wav --engine firered # 换 FireRed 引擎
  python asr_transcript.py --wav xxx.wav --no-vad         # 整段一次过（对照用）
"""
import argparse
import os
import sys

from crispasr_common import (AsciiAlias, Cancelled, CrispError, MODEL_ALIGNER, MODEL_QWEN_CPU,
                              MODEL_QWEN_GPU, MODEL_SENSEVOICE, MODEL_VAD, TempOut, ascii_temp_dir,
                              check_cancel, check_install, emit_error, emit_progress, fail,
                              force_utf8_stdout, load_recognize_json, make_crisp_sink, model_path,
                              probe_duration, run_stream, set_progress_file, write_result)

ENGINE_BACKEND = {"qwen": "qwen3", "sensevoice": "sensevoice", "firered": "firered-asr"}
ENGINE_MODEL = {
    ("qwen", False):       MODEL_QWEN_GPU,
    ("qwen", True):        MODEL_QWEN_CPU,
    ("sensevoice", False): MODEL_SENSEVOICE,
    ("sensevoice", True):  MODEL_SENSEVOICE,
    ("firered", False):    "firered-asr2-aed-f16.gguf",
    ("firered", True):     "firered-asr2-aed-q8_0.gguf",
}
PUNC_MODEL = "fireredpunc-q8_0.gguf"


def export_vad (exe, cwd, audio, path):
    """导出 VAD 段边界（可随时取消）。失败返回 False，由调用方回退到普通 --vad。"""
    try:
        run_stream ([exe, "-f", audio, "--vad", "-vm", model_path (MODEL_VAD),
                     "--vad-export-raw", path], cwd, "vad")
    except Cancelled:
        raise
    except CrispError as e:
        sys.stderr.write (str (e)[:600] + "\n")
        return False
    return os.path.exists (path)


def main():
    force_utf8_stdout()
    ap = argparse.ArgumentParser()
    ap.add_argument ("--wav", required=True, help="角色干声")
    ap.add_argument ("--out", default=None, help="输出 JSON（默认 <wav目录>/words_asr.json）")
    ap.add_argument ("--engine", choices=["qwen", "sensevoice", "firered"], default="qwen")
    ap.add_argument ("--cpu", action="store_true", help="用 cpu\\crispasr.exe（不占显存）")
    ap.add_argument ("--lang", default="zh")
    ap.add_argument ("--chunk-sec", type=float, default=12.0, help="VAD 段长上限，0=不重切")
    ap.add_argument ("--no-vad", action="store_true", help="整段一次过（对照用，字面会掉）")
    ap.add_argument ("--no-align", action="store_true", help="不要词级时间戳（最省时，但本程序需要）")
    ap.add_argument ("--context", default="", help="热词注入（人名/地名/术语，逗号分隔）")
    ap.add_argument ("--punc", action="store_true",
                     help="强制加 fireredpunc（千问自带标点，默认不加，加了会插坏）")
    ap.add_argument ("--progress-file", default="",
                     help="进度文件（宿主读它画进度条；同目录 .cancel 表示请我们停手）")
    a = ap.parse_args()
    set_progress_file (a.progress_file)
    emit_progress (0.01, "准备识别")

    wav = os.path.abspath (a.wav)
    if not os.path.exists (wav):
        fail (f"音频不存在: {wav}")

    out = os.path.abspath (a.out or os.path.join (os.path.dirname (wav), "words_asr.json"))
    os.makedirs (os.path.dirname (out), exist_ok=True)

    # 纯 CPU 便携版仅随包附带 sensevoice-small-q4_k.gguf：若外部调用未显式指定 --engine，自动切到 sensevoice
    engine = a.engine
    if engine == "qwen" and a.cpu:
        if (not os.path.exists (model_path (MODEL_QWEN_CPU))
                and os.path.exists (model_path (MODEL_SENSEVOICE))):
            engine = "sensevoice"

    model_name = ENGINE_MODEL[(engine, a.cpu)]
    emit_progress (0.03, "检查 CrispASR 与模型")
    try:
        exe, cwd = check_install (a.cpu,
                                  need_qwen=False,
                                  need_aligner=(not a.no_align),
                                  need_vad=(not a.no_vad),
                                  need_model=model_name)
    except CrispError as e:
        fail (str (e))

    model = model_path (model_name)
    if a.punc or engine == "firered":
        pm = model_path (PUNC_MODEL)
        if not os.path.exists (pm):
            fail (f"缺少标点模型: {pm}")

    tag = f"{engine}/{'CPU' if a.cpu else 'GPU'}"
    print (f"[{tag}] {os.path.basename (model)}", flush=True)

    words, text, duration = [], "", 0.0
    vadjson = None
    try:
        with TempOut() as of:
            with AsciiAlias (wav) as audio:
                check_cancel()
                emit_progress (0.06, "读取音频时长")
                duration = probe_duration (audio)
                print (f"音频 {duration:.1f}s", flush=True)
                emit_progress (0.09, "音频 {:.0f} 秒".format (duration))

                vadopt = []
                if a.no_vad:
                    vadopt = ["-ck", "3600"]
                    print ("[cut] 整段一次过，跳过 VAD（字面会掉 8~15%，仅作对照）", flush=True)
                elif a.chunk_sec and a.chunk_sec > 0:
                    ck_sec = max (1, int (round (a.chunk_sec)))
                    vadjson = os.path.join (ascii_temp_dir(), f"vm_vad_{os.getpid()}.json")
                    if os.path.exists (vadjson):
                        os.remove (vadjson)
                    check_cancel()
                    emit_progress (0.12, "静音检测（VAD 切分）…")
                    if export_vad (exe, cwd, audio, vadjson):
                        vadopt = ["--vad-import", vadjson, "-ck", str (ck_sec)]
                        print (f"[vad] 段边界已导出，按 {ck_sec}s 上限重切", flush=True)
                    else:
                        vadopt = ["--vad", "-vm", model_path (MODEL_VAD)]
                        print ("[vad] 导出失败，回退普通 --vad", flush=True)
                    check_cancel()
                    emit_progress (0.24, "VAD 切分完成")
                else:
                    # --chunk-sec 0：启用普通 VAD，不做额外重切
                    vadopt = ["--vad", "-vm", model_path (MODEL_VAD)]

                cmd = [exe, "--backend", ENGINE_BACKEND[engine], "-m", model,
                       "-f", audio, "-l", a.lang] + vadopt
                if not a.no_align:
                    cmd += ["-am", model_path (MODEL_ALIGNER)]
                if a.punc or engine == "firered":
                    cmd += ["--punc-model", model_path (PUNC_MODEL)]
                if engine == "qwen" and a.context.strip():
                    cmd += ["--context", a.context.strip()]
                cmd += ["-sp", "-pp", "-oj", "-ojf", "-of", of]

                emit_progress (0.26, "加载模型…")
                try:
                    _, dt = run_stream (cmd, cwd, engine, make_crisp_sink (0.26, 0.88, "识别"))
                except Cancelled:
                    raise
                except CrispError as e:
                    fail (str (e))
                emit_progress (0.88, "识别完成，整理词表")
                print (f"[{tag}] 识别完成 {dt:.1f}s", flush=True)

            jsonp = of + ".json"
            if not os.path.exists (jsonp):
                fail ("crispasr 跑完了但没写出 JSON，请检查临时目录权限")

            emit_progress (0.92, "解析识别结果")
            try:
                words, text = load_recognize_json (jsonp)
            except Exception as e:
                fail (f"解析识别结果失败: {e}")
    finally:
        if vadjson and os.path.exists (vadjson):
            try:
                os.remove (vadjson)
            except OSError:
                pass

    if not words:
        if a.no_align:
            fail ("已开启 --no-align，未生成词级时间戳")
        fail ("识别结果为空（音频可能全是静音，或模型未加载成功）")

    emit_progress (0.97, "写入词表")
    write_result (out, words, text, duration)
    emit_progress (1.0, "完成，共 {} 词".format (len (words)))
    print (f"完成: {len (words)} 词 → {out}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Cancelled:
        emit_error ("已取消")
        sys.exit (143)          # 143 = 被取消：宿主据此显示"已取消识别"，不算失败
    except SystemExit:
        raise
    except Exception as exc:
        fail (f"识别脚本异常: {exc}")
